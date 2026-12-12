# Cross-Platform Drive Preflight

`files portability-check` inspects a selected directory read-only before it is copied to a Windows, macOS, Linux, or FAT32 destination profile. The core also accepts an optional existing destination directory so it can report evidence from the actual mounted volume.

```text
nudglet files portability-check ./submission --target windows --destination /mnt/usb --json
```

The scan checks target filename and path rules, Unicode name collisions, FAT32 file-size limits, symbolic links and Windows reparse points, hard-link relationships, sparse allocation, POSIX permission distinctions, extended attributes, and Windows named data streams. It also inspects access-control-list presence and selected native filesystem flags that can affect copying.

## Filesystem and ACL evidence

The JSON `source_filesystem` object identifies the source filesystem when the current operating system exposes that information. On Windows it reports the volume filesystem name, component limit, and volume flags for case-search support, per-directory case sensitivity, case preservation, persistent ACLs, named streams, sparse files, hard links, reparse points, extended attributes, compression, encryption, and read-only state. On macOS it reports the filesystem type and read-only mount state. On Linux it reports a bounded set of common filesystem types and the read-only mount state. An explicitly selected destination directory produces a separate `destination_filesystem` object with the same bounded filesystem identification and read-only evidence. Windows also reports supported volume features and queries the active case-sensitive-directory flag from the opened directory handle. macOS queries the selected volume's case-sensitivity, case-preservation, symbolic-link, hard-link, and sparse-file capability bits when valid. Linux queries the selected directory's case-fold flag when the kernel headers and filesystem expose it; an absent case-fold flag does not establish general case behavior.

The `features` arrays use `present`, `absent`, `unknown`, or `unsupported` for each observation. `case_sensitive_search_supported` means the source volume supports that lookup mode; it does not prove that the source directory is configured to use it. On Windows, `destination_active_case_sensitive_directory` queries the explicitly selected directory handle with `FileCaseSensitiveInfo`; `present` means its case-sensitive-directory flag is set and `absent` means the flag is clear. If Windows reports that this information class is unavailable or unsupported, the result is `unsupported`; other query failures remain `unknown`. Other platforms return `unknown` for this Windows-specific per-directory observation, even when they report a separate volume-level or filesystem-specific case feature. `destination_volume` is present only when the explicitly selected existing destination directory was opened safely. The core does not follow a final Windows reparse point or any POSIX symbolic-link component while inspecting it. A missing, inaccessible, reparse-point, or symbolic-link destination stays `unknown`; it is not inferred from the selected operating-system profile. A destination can still change after inspection, and the eventual copy tool determines what metadata it preserves.

For entries, the scanner checks POSIX extended ACL presence on Linux and macOS, and explicit Windows DACL rules on Windows. It does not read or emit principal identities, rule contents, or Windows audit SACLs. Linux reports access/default ACL attributes without reading their payloads. Selected native flags include Windows compression/encryption attributes, macOS compression/immutable/append flags, and Linux compression/encryption/immutable/append flags when the filesystem exposes them. Findings are warnings because copy tools and destination-volume settings control what is retained.

An `unknown` or `unsupported` ACL/feature check is surfaced as a limitation and marks the scan incomplete when it prevents a decision. No claim is made that every ACL, mount option, filesystem feature, metadata stream, or copy-tool behavior was inspected. Scanning a network-mounted directory can cause ordinary filesystem reads against that mount's host; the tool does not upload reports or make application-level requests to remote services.

## Bounds and privacy

Traversal is capped by `--max-entries` and `--max-depth`; the core also bounds collision storage, retained findings, path depth, and total path bytes. Symbolic-link and reparse-point entries are not followed. A scan-limit or metadata-access failure is reported as incomplete coverage. The tool never creates, renames, deletes, or modifies source files.

Paths and finding messages can identify local files. Human-readable output shows retained relative paths, and JSON includes the same paths. The filesystem summary contains a filesystem type and feature flags, not volume labels or ACL principal identities.
