# Visual Duplicate Clusterer

Visual Duplicate Clusterer compares selected local images with deterministic perceptual fingerprints and groups likely matches for human review. It can surface resized or recompressed copies, different decoded image formats, small centered crops, slight rotations, and visually similar document photographs. It does not establish exact pixel or byte identity.

## Desktop workflow

Choose at least two image files, set the likely Hamming distance, uncertainty margin, and pair comparison budget, then choose **Find candidates**. The file picker accepts multiple explicit files. The workspace does not recursively traverse folders. **Cancel** stops decoding or fingerprint comparison; canceled or failed runs do not show partial results. **Clear selection** removes the selected paths and report. Inputs are read locally and never changed.

The **Likely clusters** tab lists connected components formed only from likely-match links. The **Candidate pairs** tab includes both likely and uncertain candidates. Selecting a pair shows its Hamming distance, normalized perceptual score, crop windows, rotation variants, detail classification, and side-by-side image previews. The **Image inventory** tab shows decoded dimensions, low-detail status, luminance variation, and every generated fingerprint variant.

Low-detail collisions remain uncertain, even when their fingerprints match closely. An uncertainty-margin match is also labeled uncertain and does not join a likely cluster. Candidate pairs are review hints; a score is not a probability, a duplicate guarantee, or proof of shared source pixels.

## CLI folder discovery

The CLI accepts explicit files or directories. Directories require `--recursive`; files discovered below them are sorted by normalized path before analysis. It includes PNG, JPEG, BMP, TIFF, and WebP files, skips other regular-file extensions, never follows symbolic links, and fails with an error if traversal cannot complete or `--max-images` would be exceeded. JSON reports the input basenames beside their stable image indexes and records whether recursion was used, which entries were skipped, and the decoded-pixel budget. The CLI permits at most 2,000 selected images and 64 million decoded pixels in one run; each compressed input and decoded image is bounded by the decoder's 64 MiB and 16-million-pixel limits. `--likely-distance`, `--uncertainty-margin`, `--low-detail-deviation`, `--max-comparisons`, and `--max-pairs` control the review thresholds and work/output caps. Basenames are included for local review; full paths are not returned.

## Detection model and limits

The core computes a 64-bit luminance difference hash from a 9-by-8 sample grid for 15 variants: the full frame and centered 90% and 80% crops, each at 0°, ±2°, and ±4°. Pairs within the likely threshold are classified as likely only when neither image is low detail. Pairs within the uncertainty margin remain uncertain. Clusters are connected components of likely links only. The report warns when pair comparisons or candidate retention are truncated because affected clusters may be incomplete.

The desktop workspace accepts up to 250 files, 64 MiB per compressed image, and 256 MiB combined compressed input. It decodes PNG, JPEG, BMP, TIFF, and WebP through the linked FFmpeg software decoder, using at most 8 million pixels per image and 32 million pixels across the selection. Animated inputs are represented by their first decoded frame. The default pair budget is 50,000 comparisons and can be raised to the core limit of 500,000; at most 20,000 candidate pairs are retained in the desktop workspace. Each path is an ordinary non-symlink file. Windows network, unknown, and non-local drives are rejected. POSIX systems may not be able to distinguish a network mount from a local mount.

The fingerprint is a visual similarity signal, not OCR or semantic document comparison. Other crops, rotations, perspective changes, color transforms, or severe edits may be missed. Similar-looking low-detail images can collide. Review the source images before acting on a candidate.
