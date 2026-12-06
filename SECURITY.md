# Security policy

Nudglet treats user-supplied files and network responses as untrusted input. Diagnostics are read-only. Citation DOI resolution and URL accessibility checks are explicit opt-in operations; the CLI discloses the destinations and request data before requiring `--confirm-network`. Full document text is not sent, and remote destinations may log DOI, URL, or normal HTTP request metadata. Known limitations are reported in the command output and tracked in `IMPLEMENTATION_STATUS.md`.

## Reporting a vulnerability

If GitHub private vulnerability reporting is enabled for this repository, use the repository's **Report a vulnerability** action. If it is unavailable, contact the maintainers privately before sharing exploit details. Do not include credentials, private documents, or weaponized samples in a public issue.

## Security expectations

- Preserve original files and write transformations to separate outputs.
- Validate file signatures and paths; do not trust extensions or archive names.
- Apply resource limits and honor cancellation for long-running work.
- Revalidate redirect destinations and block private-network access in external URL inspection.
- Disable implicit proxy routing for citation URL checks and reject nonpublic destinations at socket creation, including destinations reached through redirects.
- Do not transmit user content without a clear disclosure and explicit consent.
- Record security limitations instead of claiming unimplemented protections.
