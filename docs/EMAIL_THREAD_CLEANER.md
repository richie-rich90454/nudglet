# Email Thread Cleaner

Email Thread Cleaner makes a reviewable copy of pasted or locally stored UTF-8 email text. It never changes the source file. Cleaning is heuristic, so every detected range should be reviewed before the preview is copied or saved.

## Command line

```text
nudglet text email-clean --file copied-email.txt --json
nudglet text email-clean --file copied-email.txt --json --reveal-removed-text
nudglet text email-clean --stdin --keep-quoted-history
```

The command accepts a text argument, `--file`, or `--stdin`. Select exactly one input source. Add `--keep-quoted-history`, `--keep-signatures`, `--keep-forwarding-headers`, `--keep-duplicate-footers`, or `--keep-mailing-list-boilerplate` to retain a category. JSON output includes the cleaned preview, byte counts, removed line count, one-based source line ranges, and half-open source byte ranges.

Exact removed excerpts are hidden by default. Pass `--reveal-removed-text` to include them in JSON or append them to human-readable output. Excerpts can contain private email content, so use the flag only when you want that text included in the output.

The desktop workspace keeps the original text visible beside the cleaned preview and detected source ranges. Each selected range can be revealed on demand; changing the selection or source hides it again. The excerpt panel displays at most 8 KiB and reports when a longer range is shortened. Copy and save controls activate only after a preview is created; save creates a new file exclusively and verifies its contents.

## Recognition rules

The cleaner uses conservative, local text patterns rather than inferring message structure from sender identity or mail-server metadata.

| Category | Removal evidence and limits |
| --- | --- |
| Quoted history | A conventional “On … wrote:” header must be followed by at least two `>` quote lines. Terminal quote blocks require at least two consecutive quoted lines and a blank separator. A recognized “Original Message” marker is removed only when followed by a plausible `From` plus another header field. Inline quotes without a reply boundary remain. |
| Forwarding headers | A forwarded-message marker must be followed by a `From:` field and at least one other recognized header. Folded header continuation lines are included. The forwarded body and the separator after the headers stay in the preview. |
| Signatures | A standalone `--` delimiter near the end is recognized only when followed by 1–10 nonblank lines totaling at most 2 KiB. A small set of known mobile signatures is recognized at the end. |
| Mailing-list boilerplate | A recognized unsubscribe, subscription, preferences, browser-view, or list header phrase must begin a line in the last 40 lines. Every remaining nonblank line must look like footer text or a link; the tail is limited to 10 nonblank lines and 2 KiB. |
| Duplicate footers | Repeated confidentiality, copyright, or rights lines are compared after ASCII case folding and collapsing spaces and tabs. Only repeated lines inside a terminal footer region of at most 40 lines are removed. Unique legal text is retained. |

Ambiguous text is retained. An isolated “wrote:” header, an incomplete forwarded marker, a boilerplate phrase followed by ordinary message text, or a signature delimiter followed by a long body does not qualify for removal.

## Source evidence and bounds

The core API accepts at most 1 MiB and 100,000 lines of valid UTF-8 without NUL bytes. It preserves original CR, LF, and CRLF line endings in the preview. Each removal report contains its category, inclusive one-based line range, half-open zero-based byte range, and the exact removed source bytes including their original line endings. The input is a read-only view and remains unchanged.

For privacy, CLI output omits removal excerpts unless explicitly revealed. The core and desktop operate locally and do not send message text to a service.

Recognition is intentionally limited: it does not parse MIME, decode HTML, inspect `.eml` containers, infer localized reply headers, identify arbitrary custom mobile signatures, or prove that a quoted passage is redundant. Review the preview before using it.
