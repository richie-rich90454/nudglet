# Corrupt Media Triage

Corrupt Media Triage performs bounded, read-only structural checks on selected MP4 and QuickTime files. It never rewrites the input and never claims to recover bytes that are missing from a damaged file.

The analyzer checks ISO Base Media box framing, movie and track headers, classic sample tables, timestamp/sample-count consistency, chunk mappings, and sample ranges within `mdat` payloads. For fragmented files, it also checks `mfhd` sequence values, `tfhd` track references and defaults, `tfdt` decode-time continuity, `trun` framing and sample counts, and determinable sample-run ranges within media data.

Fragment sample timing and byte-range checks require enough information in the selected file to resolve the sample durations, sizes, and data base. When those values are absent or ambiguous, the report marks coverage incomplete instead of guessing. Sequence or decode-time discontinuities are reported as evidence and do not prove that a file cannot play.

The analyzer does not decode packets, inspect codec bitstreams, validate playback, rebuild indexes, repair the file, or recover physically missing media. It does not interpret arbitrary metadata strings. Reports use fixed diagnostic text, track numbers, box counts, and byte offsets.

The core caps the selected input at 256 MiB, the box scan at 100,000 boxes, track summaries at 128 tracks, nesting at 16 levels, table work at 1,000,000 entries, and findings at 4,096. Cancellation is checked during box traversal, track processing, and fragment traversal. Caller-supplied limits can lower, but not raise, the hard caps.

The CLI can emit human-readable or JSON reports. The desktop workspace reads selected local files, performs cancellable analysis, and displays paged findings and track summaries. The source file is never changed.
