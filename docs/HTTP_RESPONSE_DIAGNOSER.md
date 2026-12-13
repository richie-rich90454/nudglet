# HTTP Response Diagnoser

The HTTP Response Diagnoser inspects HTTP/1.0 and HTTP/1.1 request and response messages that you provide. It never sends a request, follows a redirect, resolves a hostname, or verifies a remote TLS connection. TLS and transport findings are based only on an observation supplied by you.

It can report unexpected status codes, malformed or conflicting headers, content type and encoding clues, transfer framing issues, redirect inconsistencies, CORS evidence, payload truncation, and response bodies supplied for statuses or methods that forbid them. CORS context can come from the optional request message or from explicit origin, method, and header-name fields.

## Command line

Use local message files or standard input:

```text
nudglet project diagnose-http --request-file ./request.http --response-file ./response.http --expect-status 200 --json
cat ./response.http | nudglet project diagnose-http --response-stdin --json
nudglet project diagnose-http --response-file ./response.http --output ./http-report.json
```

`--request-file` supplies optional request evidence. Choose one response source: `--response-file`, `--response-stdin`, or a caller-reported `--failure`. Each file or message is limited to 2 MiB. File inputs must be ordinary local files; symbolic links and network paths are rejected. The diagnoser does not change the selected files.

`--json` writes structured output to the terminal. `--output` writes the same structured report to a new file and refuses to replace existing files or either selected message file. Reports include status/count metadata, validated header names, and diagnostic findings. Header values, body bytes, request paths, redirect paths, queries, fragments, and CORS origins are omitted. Redirect hostnames are hidden by default; `--include-redirect-hostnames` explicitly includes only the safe hostname summary and still omits paths, queries, fragments, and user information.

Use `--expect-status` repeatedly for acceptable status codes. CORS evidence can be set with `--origin`, `--cors-method`, repeated `--cors-header`, and either `--preflight` or `--actual-request`. These fields are evaluated locally and are not copied into the report. `--failure` accepts a caller's TLS, DNS, timeout, connection, proxy, or other transport observation; it does not run the corresponding network check.

Malformed or oversized input returns status 2. Diagnostic findings with warning or error severity return status 1. The input limits are 64 KiB of headers, 8 KiB per line, 256 headers, 1 MiB of body data, and 128 findings.

## Desktop workspace

Paste messages into the input fields or load separate local request and response files. A selected file takes precedence over text pasted into its matching field. Reads are cancellable, limited to 2 MiB per message, and reject symbolic links, devices, and network paths. The selected files remain unchanged. Use **Clear pasted text** to clear the messages, selected files, context fields, and current report.

Findings are reviewed locally in pages. Redirect hostnames remain hidden in the report view until **Reveal safe redirect hosts while reviewing** is selected. JSON export omits those hostnames unless **Include redirect hostnames in exported JSON** is explicitly selected. Exported reports never contain raw message text, header values, body contents, CORS origins, file paths, or redirect paths, queries, fragments, or user information. Reports are written as new files with exact readback verification; an existing file or a selected input file is never replaced.

This capability does not parse HTTP/2 or HTTP/3, emulate browser behavior, contact servers, inspect remote TLS/DNS, or determine whether a response is correct for an application-specific contract beyond the supplied expected statuses and CORS context.
