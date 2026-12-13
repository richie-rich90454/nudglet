# Batch Action Queue

Batch Action Queue runs selected local diagnostic actions over a file list and writes one JSON report per item plus a result manifest. It uses the same bounded queue engine as the CLI. The desktop page receives progress events while work runs, so each row shows its current state, attempt count, and current adapter phase; the progress line reports completed, running, succeeded, failed, and cancelled items.

## Registered actions

The desktop workspace and CLI share this exact 14-action allowlist. Every adapter accepts one local input file and uses fixed CLI arguments; no shell text, command name, or script can be supplied by a queue item.

| Operation | Identifier | Supported options |
| --- | --- | --- |
| PDF Structure Doctor | `nudglet.capability.014` | None |
| PDF Font & Glyph Auditor | `nudglet.capability.018` | None |
| PDF Form & Annotation Doctor | `nudglet.capability.019` | None |
| PDF Submission Preflight | `nudglet.capability.020` | `profile` path |
| File Identity | `nudglet.capability.071` | Optional `declared_mime` |
| Loudness & Clipping Auditor | `nudglet.capability.085` | `layout`; optional `source`; raw PCM also requires `sample_format` and `sample_rate` |
| Media Compatibility Doctor | `nudglet.capability.086` | `target` is `mp4` or `webm` |
| AI Provenance Inspector | `nudglet.capability.024` | None; metadata values stay omitted |
| Unicode Detective | `nudglet.capability.031` | None |
| HAR Timeline Explorer | `nudglet.capability.067` | None; source metadata and query values stay omitted, with 10,000-entry and 4 MiB report caps |
| Archive Safety Preflight | `nudglet.capability.074` | None; 4 MiB logical report cap, inspection only |
| Audio Silence & Gap Inspector | `nudglet.capability.084` | None; trim output is disabled |
| Corrupt Media Triage | `nudglet.capability.089` | None |
| Email Authentication Header Analyzer | `nudglet.capability.096` | None; analyzes supplied headers without network requests |

All 14 adapters read local input only and do not replace, extract, repair, or trim source files. Queue output is written only as new per-item JSON reports and the final manifest. The image provenance adapter omits metadata values by default; the HAR adapter omits source URLs and query values; archive findings can include archive entry names. Store generated reports in a private folder when source names or metadata are sensitive. Diagnostic exit code 1 with a valid structured report represents findings or limited coverage and is retained as a successful queue item; malformed output and command errors remain failures.

## Execution and review

- The workspace accepts up to 1,000 queued files and caps parallel actions at four. The core API supports larger queues and caller-attested safe concurrency up to its published limits.
- Inputs with the same stable reference are serialized. Actions sharing explicit resource keys are also serialized.
- Cancellation is available in the page. Running CLI children receive the cancellation token, and queued items are recorded as cancelled.
- Attempts are bounded from one to five. An adapter must mark a failure retry-safe; invalid input and output-publication failures are not replayed.
- Item JSON reports are created exclusively, so existing paths are never overwritten. The final manifest is also created exclusively and checked by reading it back.
- The in-page coverage is the fraction of queued items that reached a final state. The version-2 result manifest records the original bounded request, per-item state, attempts, retry-safety attestation, bounded failure summary, output paths, output sizes, and aggregate counts.

## Resume a saved queue

The CLI resumes only a result manifest the caller selects explicitly: `nudglet batch run --resume-manifest PRIOR_RESULT.json --output-directory EXISTING_DIR --output-manifest NEW_RESULT.json`. The desktop page has **Load saved queue…** for the same version-2 result manifest. Both keep the original work IDs and request order. Successful items and permanent failures stay as recorded. Items still queued or cancelled before their first attempt can run; failed or interrupted items run again only when the prior executor explicitly recorded that replay is safe. Replayed terminal outcomes remain in a bounded per-item history. The configured attempt limit is cumulative across the original run and resumes. A resume requires a new result manifest path. Use an output folder that has no existing report for any item that needs to run again; exclusive creation prevents replacement.

The version-2 result manifest stores local input paths and action options in its `request` section so it can reconstruct the queue. That can include a selected profile path and other local filenames. Keep result manifests in a private location when those details are sensitive. Older version-1 result reports do not contain enough request information to resume; they remain readable as reports but must be rerun from a version-1 request manifest.

Choose an existing ordinary output folder and a new manifest path. If an item report or the manifest already exists, choose a different destination. Inputs are read by the selected diagnostic and remain unchanged.

## Limits

The workspace exposes the 14 adapters above, one input per item, a 1,000-item queue, and a four-worker maximum. The core queue allows up to 10,000 work items and 32 safe workers, but those larger limits are not exposed by this workspace. Each action report is capped at 8 MiB. HAR timeline output is further bounded to 10,000 entries and 4 MiB; archive safety's logical report limit is 4 MiB. Progress phases cover isolated diagnostic launch, structured-report validation, and per-item publication; adapters do not expose their internal parser stages. A failure while publishing the final manifest can leave successfully published per-item reports in the selected folder; the page reports this condition and does not delete those reports. The request section contains the paths and options needed to resume, while each report item uses stable input references.
