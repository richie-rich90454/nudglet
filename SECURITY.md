# Security policy

Nudglet treats user-supplied files and network responses as untrusted input. Current diagnostics are local and read-only. Their known limitations are reported in the command output and tracked in `IMPLEMENTATION_STATUS.md`.

## Reporting a vulnerability

If GitHub private vulnerability reporting is enabled for this repository, use the repository's **Report a vulnerability** action. If it is unavailable, contact the maintainers privately before sharing exploit details. Do not include credentials, private documents, or weaponized samples in a public issue.

## Security expectations

- Preserve original files and write transformations to separate outputs.
- Validate file signatures and paths; do not trust extensions or archive names.
- Apply resource limits and honor cancellation for long-running work.
- Revalidate redirect destinations and block private-network access in external URL inspection.
- Do not transmit user content without a clear disclosure and explicit consent.
- Record security limitations instead of claiming unimplemented protections.
