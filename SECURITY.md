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
- Local transfer invitations are short-lived bearer credentials. Bind listeners only to the explicitly selected private numeric interface, require two-sided authenticated safety-code confirmation, encrypt payload records, review the exact offer before accepting bytes, and publish received files only after integrity verification without replacing existing files.
- Record security limitations instead of claiming unimplemented protections.

## Local engine packages

Engine catalogs and packages are selected from local files. Catalog import is an explicit user trust decision; the catalog format does not authenticate its own contents. Package signatures use the exact signer and key ID supplied by the trusted catalog. For the supported Ed25519 format, the user selects a local public-key PEM, reviews its SHA-256 fingerprint, and explicitly trusts that key for the current session. The key can be forgotten during that session, is not persisted, and is never discovered or downloaded by Nudglet. Package installation is limited to the manager's per-user archive store; the manager does not run vendor installers or execute package code. Activation currently exposes a read-only directory lease to local consumers.

Private temporary-workspace APIs create randomized, application-owned directories and remove entries without following symbolic links or reparse points. Feature-specific staging flows are being migrated to that shared API; consult `IMPLEMENTATION_STATUS.md` for remaining coverage.
