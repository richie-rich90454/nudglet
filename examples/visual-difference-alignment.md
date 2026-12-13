# Visual Difference & Alignment

Use the desktop workspace to compare two local raster images. Choose a reference and comparison image, select the alignment and preview modes, then choose **Compare images**. The tool decodes and analyzes both inputs asynchronously; **Cancel** requests cancellation. Source images are read-only.

## Alignment and preview

- **Identity** compares matching pixel coordinates.
- **Estimate translation** searches for a bounded translational alignment, with a configurable maximum shift and minimum confidence. The estimate is applied only when the core's confidence checks pass. Review alignment and coverage before relying on the measurements.
- **Supplied affine** uses the six entered coefficients to map reference coordinates into the comparison image. This transform is caller supplied and always needs visual review.
- **Difference heatmap** shows thresholded differences in red, below-threshold values in grayscale, and uncovered reference pixels in blue.
- **Overlay** blends the reference and aligned comparison using the selected comparison opacity.
- **Aligned comparison** shows the sampled comparison image at full comparison opacity. It is a review preview, not a saved or transformed source file.

The findings view summarizes dimensions, alignment, coverage, RGB metrics, and configured settings. Region metrics split the reference into a configurable grid and report per-region RGB differences. The threshold applies to absolute RGB channel differences; metrics are exact pixel arithmetic.

## Bounds and output

The decoder accepts PNG, JPEG, BMP, TIFF, and WebP raster images. Animated inputs use their first decoded frame. Each compressed image is limited to 64 MiB and 16 megapixels; comparison dimensions are limited to 8,192 pixels per axis. Region grids are limited to 32 rows and 32 columns, and automatic translation search to 512 pixels. The core also bounds decoded and comparison-preview memory.

**Export report** creates a new text file, refuses to replace an existing file, verifies the written bytes, and keeps source paths and image pixels out of the report. It includes dimensions, alignment, coverage, selected settings, and region metrics. The visual preview is not exported; it remains in memory for review.

This capability compares raster pixels only. It does not measure perceptual similarity, run OCR, compare image meaning, or analyze document structure or layout. Similar pixels do not establish semantic or exact-document equivalence. Review the original images and the preview alongside the measurements. No image upload or source modification takes place. Windows network and unclassified drives are rejected; POSIX network mounts cannot be reliably identified, so choose local paths.
