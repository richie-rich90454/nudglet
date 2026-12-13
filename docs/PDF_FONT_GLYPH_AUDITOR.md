# PDF Font & Glyph Auditor

PDF Font & Glyph Auditor performs a bounded, read-only inspection of a local PDF's page resources and nested Form XObject resources. It reports each discovered font use, its PDF object identity when available, resource path, font name and subtype, encoding name, embedding evidence, a limited substitution-risk assessment, and whether a ToUnicode stream object is present. It also reports parser warnings and incomplete page-tree or resource traversal.

The desktop workspace accepts an ordinary local PDF up to 32 MiB. The core caps inspection at 10,000 pages, 100,000 page-tree nodes, 20,000 font uses, 32 levels of nested Form XObjects, and 512 findings. The desktop font list displays at most 500 entries and labels all capped or incomplete results. The selected PDF is opened read-only and is never rewritten. Cancellation is checked while reading and between qpdf operations; an active qpdf parse call may finish before cancellation is observed.

The CLI emits a JSON report to standard output:

```sh
nudglet pdf audit-fonts ./submission.pdf
```

## Coverage limits

The current qpdf-based implementation inspects object and resource evidence. It does not decode text-showing operators or extract document characters. Unsupported-glyph detection and actual glyph coverage are not performed. A reported ToUnicode stream means only that a stream object is present; its CMap contents, code-space coverage, and correctness are not validated. A six-uppercase-letter subset prefix is only a naming pattern, not proof that a font program is a complete or valid subset. A missing embedded-program reference can indicate substitution risk, but standard Base-14 fonts commonly rely on built-in viewer fonts, and an unavailable or unknown font descriptor does not prove the font is missing from a recipient's system.

This report is evidence for review, not a full PDF font-conformance audit or a guarantee that text will render identically in every viewer. It does not inspect external font availability, compare rendered glyphs, rewrite resources, or repair a PDF. For actual text extraction or glyph coverage, a PDF engine that decodes content streams and evaluates font encodings and CMaps is required.
