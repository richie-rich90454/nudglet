# Email Thread Cleaner example

Save the following as `copied-email.txt` or paste it into the desktop workspace:

```text
Thanks, I will review the draft this afternoon.

On Tue, 2 Dec 2026, Pat Example wrote:
> Please review the updated draft.
> I added the requested table.
```

Create a review report without changing the input:

```text
nudglet text email-clean --file copied-email.txt --json
```

That report includes the removal category and exact source ranges, but keeps removed text out of the output by default. To include the source excerpt explicitly:

```text
nudglet text email-clean --file copied-email.txt --json --reveal-removed-text
```

The cleaned preview retains the latest reply and its original blank-line ending:

```text
Thanks, I will review the draft this afternoon.

```

The report identifies the removed `quoted_history` lines as source lines 3–5 and includes a half-open source byte range. With the explicit reveal option, it also includes the exact removed bytes, including their original line endings. The desktop keeps excerpts hidden until you select a range and reveal it. See [the feature guide](../docs/EMAIL_THREAD_CLEANER.md) for recognition rules and conservative limits.
