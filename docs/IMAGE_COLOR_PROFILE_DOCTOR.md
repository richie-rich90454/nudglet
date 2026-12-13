# Image Color Profile Doctor

Image Color Profile Doctor inspects standalone ICC/ICM profiles, extracts embedded profiles from supported image containers, and converts explicitly described raw RGB24 pixels through a bounded ICC transform.

## Embedded profile extraction

```text
nudglet image color-profile extract-embedded photo.png photo.icc --json
```

Extraction supports JPEG ICC APP2 fragments, PNG `iCCP`, WebP `ICCP`, and classic TIFF `ICCProfile` data. It validates the image container and embedded ICC profile, then creates a new `.icc` or `.icm` output file and verifies its bytes before reporting success. Existing paths are never overwritten. If the recognized image has no embedded profile, the command reports that fact and creates no file.

Extraction reads container bytes only. It does not decode image pixels, modify the source, or preserve any image metadata in the extracted profile. Input containers are limited to 256 MiB and profiles to 4 MiB. Malformed containers, duplicate or conflicting profile records, invalid ICC data, and exceeded bounds fail without publishing an output. BigTIFF and unknown containers are unsupported.

## Standalone inspection

```text
nudglet image color-profile inspect display.icc --expected-space rgb --json
```

Inspection reports the ICC header, declared color-space and connection-space signatures, tag count, structural validity, and whether the built-in transform supports the profile. The optional expected-space value is caller supplied; it is not inferred by decoding the image. Supported values are `gray`, `rgb`, `cmyk`, `indexed`, `ycbcr`, `lab`, `other`, and `unknown`.

## Raw RGB24 conversion

```text
nudglet image color-profile convert input.rgb output.rgb \
  --width 1920 --height 1080 \
  --source-profile camera.icc --target-profile display.icc
```

Conversion requires an explicit source profile and supports ICC v2/v4 RGB matrix/TRC profiles with XYZ PCS. It processes packed raw RGB24 data, optionally with a caller-supplied row stride, and creates a new output file. Out-of-gamut channels are clipped to `[0, 1]` before 8-bit quantization. Alpha, image-container metadata, LUT profiles, rendering-intent selection, and other ICC transform forms are outside this operation.

## Privacy and safety

All operations are local. Inputs are read through bounded ordinary-file access, and output files use exclusive creation. Extraction leaves image bytes unchanged. Paths are not included in JSON reports. On POSIX systems, a network-mounted filesystem may not be distinguishable from a local filesystem.
