# PDFium source-built SDK

Nudglet builds PDFium from the pinned official source revision in
[REVISION.json](REVISION.json). The SDK workflow uses PDFium's public GN/Ninja
build, disables JavaScript and XFA support, and produces a complete static
library for each supported target. It never downloads a prebuilt PDFium
library.

The source checkout and all generated build/package files stay under the
repository-local, ignored `build/pdfium-sdk/` directory. `gclient sync` resolves
the dependency revisions declared by PDFium's pinned `DEPS` file. The workflow
pins the `depot_tools` source checkout and disables its self-update. PDFium's
official GN/Ninja and dependency setup are described in the [PDFium README](https://pdfium.googlesource.com/pdfium/+/589fed6554c785b8521e23162e071210ccdbe268/README.md).

## Supported artifacts

| Target | Hosted build environment | Library |
|---|---|---|
| Windows x64 | Windows 2025 | `pdfium.lib` |
| macOS Apple Silicon | macOS 15 ARM64 | `libpdfium.a` |
| macOS Intel | macOS 15 Intel | `libpdfium.a` |
| Linux x64 | Ubuntu 24.04 x64 | `libpdfium.a` |

Each artifact is named `pdfium-r589fed6554c-<platform>-<architecture>.zip` and
contains:

- The public embedding API headers copied from PDFium's `public/` directory.
- A complete, source-built PDFium static library.
- The PDFium license, upstream license index, and license/notice files found
  throughout the pinned PDFium checkout, including its checked-out third-party
  sources.
- `metadata/build-metadata.json`, including exact source and tool revisions,
  generated GN arguments, compiler and runner versions, and the actual gclient
  dependency revisions.
- `metadata/args.gn` and `metadata/dependency-revisions.txt` for convenient
  review of the effective build inputs.
- `SHA256SUMS`, covering every file in the unpacked SDK except the manifest
  itself, and a sibling `<archive>.sha256` checksum for the ZIP.

The ZIP is written with normalized timestamps, sorted entries, and no file
compression. This makes packaging deterministic for an identical staged SDK.
Compiler output can still vary between hosted runner image revisions; the
exact runner image and compiler versions are recorded in every artifact so a
rebuild can be compared against its original environment.

## Build locally

Run the source build on the native host and architecture:

```text
python scripts/pdfium/build_sdk.py --platform windows --arch x64
python scripts/pdfium/build_sdk.py --platform macos --arch arm64
python scripts/pdfium/build_sdk.py --platform macos --arch x64
python scripts/pdfium/build_sdk.py --platform linux --arch x64
```

Use the command matching the host. Cross-platform and cross-architecture
builds are rejected. The script checks out the pinned `depot_tools` revision,
configures the official PDFium source checkout through `gclient`, resolves the
DEPS-pinned source dependencies, writes GN settings, builds the `pdfium`
target, packages the public API and notices, and generates SHA-256 manifests.
PDFium's normal source build prerequisites still apply; the scripts do not
install system packages or download an SDK binary.

The local output for each target is written to
`build/pdfium-sdk/artifacts/<platform>-<architecture>/`. An existing artifact
is never overwritten. Remove only the generated target artifact and package
staging directory under `build/pdfium-sdk/` before deliberately rebuilding
that same target.

## CI artifacts and release publication

Manually dispatch **Build PDFium source SDK** to build all four platform
archives. The GitHub Actions run artifacts, including checksum sidecars, are
retained for 30 days.

To publish a versioned internal SDK, push the exact tag
`pdfium-sdk-r589fed6554c` after the locked revision and workflow are reviewed.
After all four source builds succeed, the workflow creates a GitHub Release in
this repository and uploads every SDK ZIP and its checksum. The workflow does
not publish when manually dispatched. Updating PDFium is a controlled source
dependency update: change the pinned PDFium revision, update `REVISION.json`,
the workflow tag gate, and this document, then review the new PDFium `README.md`,
build arguments, `DEPS`, public API, and collected notices before publishing.

The release contains the same target-specific package format the local scripts
generate. The embedded environment metadata differs between local and CI builds.
Consumers should use the exact archive and checksum for their target.
The application CMake integration accepts the unpacked package path through
`NUDGLET_PDFIUM_SDK_ROOT`. By default it looks under the matching local
`build/pdfium-sdk/artifacts/<platform>-<architecture>/` directory. When the
public headers and static library are present, it builds and installs
`nudglet-worker-pdf` next to the CLI and desktop executable. The PDFium client
locates that sibling helper without searching `PATH`; when the SDK is absent,
PDFium-dependent requests return an explicit unavailable result.
