# Markdown Asset & Link Auditor

The Markdown Asset & Link Auditor scans a local documentation folder and reports broken local targets, capitalization mismatches, missing Markdown anchors, duplicate references, and image files that no scanned Markdown reference uses. It is read-only: it does not change project files or make network requests.

## References it checks

The auditor recognizes inline and reference-style Markdown links and images, HTML `<a>` and `<area>` links, `<link>` resources, and common local resource attributes on image, script, frame, media, source, track, embed, input, and object elements. It checks responsive image candidates in `srcset` and `imagesrcset`, plus video poster images. HTML `id` attributes and named anchors contribute anchor targets; Markdown headings contribute generated heading anchors and explicit `{#id}` anchors.

Relative targets resolve from the referring Markdown file. A leading slash resolves from the selected project root. Query strings are ignored for local file lookup, percent-encoded path and fragment bytes are decoded, and remote schemes such as `https:` are left unchecked. A local file whose capitalization differs from the reference is reported separately. Repeated references to the same resolved path and fragment in a Markdown file are reported as duplicates.

Image files are identified by common raster and SVG extensions. Unused-image findings are produced only when the scan has enough coverage to inspect all discovered Markdown files and references.

## Coverage and limits

The scanner skips symbolic links and common generated or dependency directories such as `.git`, `node_modules`, `build`, and `vendor`. It reports skipped or unreadable content as a coverage limitation. It accepts UTF-8 Markdown and applies bounded limits to directory entries, files, bytes, lines, references, and findings. When a limit truncates evidence, dependent checks such as unused-image or missing-anchor claims are withheld where the scan cannot support them.

This is a bounded local auditor rather than a full renderer for every Markdown dialect. It does not resolve remote links, execute site generators, follow symlinks, inspect non-Markdown source files, or interpret arbitrary CSS and JavaScript for asset URLs. Review coverage notes before treating the report as exhaustive.
