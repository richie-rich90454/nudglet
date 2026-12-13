# Dependency License & SBOM Auditor

The desktop workspace audits dependency documents selected by the user, shows a paged local report, and can export the completed report as SPDX or CycloneDX JSON. It does not edit the selected project files, contact a package registry or the network, start a package manager, or execute project code.

## Audit a project

1. Choose the project folder that will anchor project-relative source paths.
2. Add only the dependency files to inspect. The workspace does not search or recurse through folders.
3. Review the selected-file list and run the audit.
4. Browse findings, components, relationships, and the license inventory. Source paths and package values stay hidden until their separate disclosure controls are enabled.

Supported profiles are `package.json`, `package-lock.json` (lockfile versions 1 through 3), `Cargo.toml`, `Cargo.lock`, and `vcpkg.json`. The matching file name selects the parser profile. Other package formats, differently named files, and features outside those parsers are not interpreted. Lockfiles provide concrete versions and dependency edges where available; manifest-only data can leave versions or relationships unresolved.

Only recognized SPDX license-expression syntax and identifiers are treated as declared. Missing or unsupported declarations remain unresolved. Potential license compatibility findings use a small heuristic set and require human review; they are not legal advice. The report is bounded and may mark components, relationships, findings, or report data as truncated. Cancellation discards partial audit results.

Hard limits are 1,000 documents; 1 MiB per document; 16 MiB total input; 200,000 JSON/TOML nodes; nesting depth 128; 100,000 components; 200,000 relationships; 20,000 findings; and 8 MiB of bounded report data and exported JSON.

## Export an SBOM

After an audit completes, open **Generate SBOM**, select the format explicitly, choose an output path, and start the export. The workspace creates a new local file exclusively. It refuses an existing destination rather than replacing it, flushes the new file, and verifies the exact bytes by reading them back. If writing, readback, or cancellation fails, it removes the incomplete file when possible and reports whether cleanup succeeded.

- **SPDX JSON 2.3** requires a creation timestamp. The workspace captures the real UTC system-clock time when export begins and embeds that value as `creationInfo.created`; it does not invent a fixed time. As a result, repeated SPDX exports of the same report differ by timestamp.
- **CycloneDX JSON 1.5** omits its optional timestamp and remains deterministic for the same report.

Cancellation is checked before serialization and during bounded file writes and readback. The core serializers do not accept a cancellation token, so a cancel request during serialization is handled after that bounded serialization call returns; no output file has been created at that point.

The exported SBOM is generated from the audit report, not from the display controls. It can contain package names, versions, package URLs, license declarations, relationships, and project-relative source references even while those values are hidden in the desktop review. Check the selected destination and intended disclosure before sharing the generated file.

## Coverage and limitations

The workspace inspects only explicitly selected files beneath the chosen project root. It refuses unsupported names, unsafe paths, symbolic links, oversized files, and files that change during reading. It does not infer licenses or claim a complete inventory when a parser profile or lockfile feature is unsupported. The output reports the core's bounded findings and truncation state; it is not a substitute for a package ecosystem's own resolver or a legal review.

SBOM output is limited to 8 MiB. On Windows, network, UNC, and unknown locations are rejected. On Unix-like systems, the output directory is opened component-by-component without following symbolic links; a remote filesystem mounted into the local directory tree is not reliably distinguishable from a local volume. Export destinations must have an available parent directory and a new file name. The report is copied into the selected format without applying the on-screen path/value concealment controls.
