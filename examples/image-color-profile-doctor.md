# Image Color Profile Doctor

Inspect a standalone profile and compare its declared channel space with a space supplied by the caller:

```text
Nudglet image color-profile inspect display.icc --expected-space rgb --json
```

Convert an explicitly described raw RGB24 raster:

```text
Nudglet image color-profile convert pixels.rgb converted.rgb --width 1920 --height 1080 --source-profile camera.icc --target-profile display.icc
```

Inspection reads a bounded `.icc` or `.icm` file; it does not open an image container, detect an absent embedded profile, or extract embedded profiles. Conversion requires an explicit source and target profile and accepts raw packed RGB24 pixels only. It supports ICC v2/v4 RGB matrix/TRC profiles with XYZ PCS. LUT based profiles, non-RGB spaces, other PCS forms, and other profile versions can be inspected when structurally valid, but cannot be converted by the built-in transform. The transform does not use the profile header's rendering intent or a color-management engine. Out-of-gamut channels are clipped to `[0,1]` before 8-bit quantization. The output is raw RGB24: no target profile, alpha channel, image container, or container metadata is written or preserved.
