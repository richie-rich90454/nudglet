# JWT / JWS Inspector

The JWT / JWS Inspector decodes compact token segments locally and reports header and payload structure, registered claim summaries, signature-segment framing, and parser findings. It does not verify signatures, check trust, confirm an issuer, or determine whether a token is safe to use.

## Desktop workflow

Open **JWT / JWS Inspector**, paste a compact token, and choose **Inspect JWT/JWS**. The report shows token size, compact-structure validity, payload parsing state, signature-segment structure, claim count, and privacy-safe findings. Decoded header, payload, and claim values are hidden by default. Select **Reveal decoded values (sensitive)** to display them in the report. Editing the token clears the prior report; **Clear** removes the token and report from the visible workspace.

The input is limited to 1 MiB. Header, payload, and signature segments have separate size bounds, and JSON parsing has depth, event, and output caps. The workspace runs parsing asynchronously and supports cancellation.

## Command line

The CLI also hides decoded values by default:

```text
nudglet data jwt-inspect --file ./token.txt --json
type token.txt | nudglet data jwt-inspect --stdin --reveal-values --json
```

Use `--reveal-values` only when the terminal and output destination are appropriate for sensitive claims. Avoid placing bearer tokens directly in shell history. The tool parses compact JWS/JWT syntax and base64url segments; the reported algorithm and signature structure are untrusted token contents. Signature verification is always `not_attempted`.

This tool does not use a key, contact a server, or validate issuer, audience, or expiration policy. A decoded claim is not evidence that the token is authentic or currently valid.
