# Nudglet

**Small fixes. One shortcut away.**

Nudglet is a local-first native desktop utility suite written in C++20. Its full product specification and 100-capability catalog are in [FULL_PLAN.md](FULL_PLAN.md).

## Current development state

The current build produces a command-line application and shared C++ core. Two diagnostics are available:

- `file identify` checks a file header against common format signatures and reports extension mismatches.
- `files portability-check` scans a directory against Windows, macOS, Linux, or FAT32 filename and size rules.

The desktop shell and remaining capabilities are not implemented yet. See [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md) for verified progress. The current tools report their detection limits and do not modify input files.

## Build

Requirements: CMake 3.28 or newer, Ninja 1.11 or newer, Git, and a C++20 compiler. The vcpkg bootstrap is repository-local and does not modify the global toolchain.

On Windows, run:

```powershell
.\scripts\bootstrap-vcpkg.ps1
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

On macOS or Linux, run:

```sh
./scripts/bootstrap-vcpkg.sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Use the `release` preset for optimized builds. The manifest and registry baseline are pinned in `vcpkg.json` and `vcpkg-configuration.json`.

## Command-line usage

```text
nudglet file identify ./submission.pdf --json
nudglet files portability-check ./submission --target windows --json
nudglet files portability-check ./submission --target fat32 --max-file-size 4294967295
```

`file identify` exits with status 2 when the file is empty, unknown, truncated, or its extension conflicts with a recognized signature. `files portability-check` exits with status 1 when it finds an error-level incompatibility. Both commands preserve the input tree.

## Privacy and file safety

The current diagnostics run locally and read only the file header or directory metadata they need. They do not upload content, alter source files, or automatically open decoded destinations. Network-dependent and AI-assisted features are not available in the current build.

## License

Nudglet is licensed under GPL-3.0-only. See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
