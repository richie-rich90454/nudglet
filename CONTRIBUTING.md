# Contributing to Nudglet

Nudglet follows the architecture and product requirements in `FULL_PLAN.md`. Contributions should implement a concrete behavior in the shared C++20 core, preserve input files, report errors clearly, add meaningful tests, and describe actual platform support.

## Development workflow

1. Read the relevant section of `FULL_PLAN.md` and check `IMPLEMENTATION_STATUS.md`.
2. Use the repository-local vcpkg bootstrap and a CMake preset.
3. Keep processing logic in the shared core so the CLI and desktop application can call the same implementation.
4. Add valid-input, invalid-input, boundary, and failure-path tests for the behavior being changed.
5. Build the affected target and run the relevant CTest cases.
6. Update the status tracker only when the evidence supports the new status.
7. Use a focused Conventional Commit written in American English.

Do not advertise an operation as complete while its implementation, validation, tests, or required integration remain unfinished. Do not add global toolchains or commit generated build output, downloaded binaries, secrets, or user data.

## Code style

Use C++20, RAII, explicit ownership, descriptive names, and the repository's `.clang-format` settings. Keep platform-specific code inside platform adapters. Do not add a prohibited runtime or GUI framework from `FULL_PLAN.md`.
