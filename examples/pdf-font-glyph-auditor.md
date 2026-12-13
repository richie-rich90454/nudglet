# PDF Font & Glyph Auditor example

Inspect a local PDF from the command line:

```sh
nudglet pdf audit-fonts ./submission.pdf
```

The JSON report includes the page count, traversal-completeness flags, font-use records, embedding and substitution evidence, Unicode-map stream presence, and parser findings. A font record may report `glyph_coverage: "not_evaluated"` and `text_extraction: "unavailable"`: this means the tool did not decode page text or test whether each character has a usable glyph. A `stream_present` Unicode map status confirms only that a ToUnicode stream object exists; the CMap contents are not validated.

The native workspace presents the same bounded evidence in separate summary, font-use, and findings panes. It opens the PDF for reading only and does not modify or export a changed copy. If page or resource traversal is incomplete or a report cap is reached, use the explicit coverage flags before relying on the visible font list.
