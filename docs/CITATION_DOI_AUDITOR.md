# Citation & DOI Auditor

Citation & DOI Auditor reviews UTF-8 document text locally. It checks common numeric and author-year citation markers against recognizable bibliography entries, reports missing or uncited entries, duplicate references, likely missing fields, DOI structure, and possible style inconsistencies. It does not edit the source or create references.

## Desktop workflow

1. Paste text into **Source text** or choose **Open text** for a local `.txt` or Markdown file.
2. Select **Audit locally**. The source is not sent to a network service.
3. Select a finding to see its explanation, byte offset, matched text, and a bounded source excerpt. Correct the document yourself, then rerun the audit.
4. For optional remote checks, switch to **Optional online checks**, inspect each extracted DOI or URL, add only the targets you want, review their complete values, and explicitly check the consent box.
5. Choose **Check selected online**. Cancel is available while a local audit or remote request is running.

Changing source text clears the previous report and any pending network consent. Remote requests include only the chosen DOI or URL strings and ordinary HTTP request metadata; the document and finding excerpts remain local. A URL can contain private values in its path or query, so inspect the full selected value before consent.

## Command line

The command accepts text directly, from one local file, or from standard input. It remains offline unless a remote-check option and the separate confirmation flag are supplied. CLI remote flags apply to every extracted DOI and URL of the requested kind; if the combined set exceeds the safe per-operation limit, the command stops and reports the limit instead of silently skipping targets. Press Ctrl+C to request cancellation during local parsing or remote checks.

```text
nudglet text citation-audit --file paper.txt --json
nudglet text citation-audit --stdin --json
nudglet text citation-audit --file paper.txt --resolve-dois --confirm-network --json
nudglet text citation-audit --file paper.txt --check-urls --confirm-network --json
```

`--resolve-dois` asks `doi.org` to resolve the extracted DOI identifiers and follows only individually validated public redirects. This checks resolver reachability. It does not retrieve scholarly metadata or prove that a DOI identifies the cited title, authors, date, or publication. `--check-urls` checks HTTP(S) reachability for extracted URLs. An accessible response is not a guarantee that the page is scholarly, correct, or permanent. Remote hosts may log requests.

## Limits and interpretation

- Input is limited to 1 MiB of valid UTF-8, 100,000 lines, and 20,000 recognized bibliography entries. Reports contain at most 10,000 findings; the report marks when that finding limit is reached.
- Citation matching uses bounded heuristics for common bracketed numeric citations, parenthetical author-year citations, and recognizable reference headings and entries. It does not fully parse BibTeX, LaTeX, CSL, footnote systems, every citation style, or journal-specific formatting rules. Byte offsets refer to the original UTF-8 input.
- DOI structure validation checks the `10.<numeric registrant>/<printable suffix>` shape. Structural validity alone does not prove that a DOI is registered or that its metadata matches the reference.
- Remote checks require explicit consent. One operation accepts up to 20 combined DOI and URL targets; each target is limited to 8 KiB and combined target strings to 64 KiB. Requests use standard HTTP/HTTPS ports, limit each request to 15 seconds, response headers to 16 KiB, response bodies to 64 KiB, and redirects to five.
- Credential-bearing URLs, local host names, and nonpublic IP addresses are rejected. Each redirect destination is checked before connecting, and sockets to nonpublic resolved addresses are blocked. Proxy settings are not used.
- Network outcomes describe HTTP reachability at the time of the request. Timeouts, access controls, temporary server failures, and publisher behavior can affect results; an inaccessible target is not evidence that a DOI or source is invalid.

The matching rules are intentionally conservative. Treat findings as review prompts, verify them against the actual source and the style guide in use, and keep the original document as the authority. The auditor never invents, repairs, or silently rewrites references.

## Synthetic example

See [citation-auditor-example.md](../examples/citation-auditor-example.md) for a clearly labeled fictional document and a local-only command. Its example names and DOI-like strings are made up for demonstration and must not be cited or remotely resolved.
