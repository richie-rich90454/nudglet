# Markdown Asset & Link Auditor

Use the local desktop workspace or run:

```text
nudglet docs audit-links ./docs
nudglet docs audit-links ./docs --json
```

The auditor walks the selected project folder and reports missing images, broken relative links, path capitalization mismatches, missing Markdown anchors, unused image assets, and repeated local references. It reads Markdown and image paths locally, skips common generated or dependency directories, and does not check remote URLs or change project files.

The scan is bounded. Its report includes coverage notes when directories or files cannot be read, supported Markdown files exceed a configured limit, or content has to be skipped. The parser covers common Markdown links, reference definitions, headings, HTML anchors, and HTML image/link attributes; it does not evaluate a site's generator, custom plugins, runtime routes, or theme-specific anchor rules. Treat findings as a review aid and verify any proposed fix in the documentation project.
