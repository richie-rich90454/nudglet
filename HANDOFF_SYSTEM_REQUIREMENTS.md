# Handoff: Cross-Cutting Architecture and Product Requirements

## Mission

Complete the application-wide implementation requirements in `FULL_PLAN.md` after reconciling the 100 capability rows in `IMPLEMENTATION_STATUS.md`. Capability work and platform foundations both need to be complete before the user-authorized verification phase begins.

## User constraint: implementation before verification

The user explicitly said to finish writing all feature code first and not run tests or similar checks until all tools are fully complete. Author tests and CI definitions as source, but do not configure or install dependencies, build, run tests, lint, format, benchmark, package, or execute security/behavior checks before the implementation gate is satisfied. Never label an authored check as passed.

## Shared worktree rules

- Preserve all current user work and in-flight edits. Inspect `git status` before touching shared integration files.
- Read `FULL_PLAN.md`, `IMPLEMENTATION_STATUS.md`, and the current handoffs first. Check active agent ownership before assigning or editing files.
- Keep feature-specific source lanes isolated. The primary integrator owns shared CMake, dashboard registration, README, tracker, and handoffs unless that ownership is explicitly changed.
- Keep all network behavior consent-gated, all file operations local by default, and all security claims limited to implemented behavior. Do not claim sandboxing unless it is implemented and later verified.

## System-wide implementation work still to reconcile

Use the sections below as a checklist, then verify each item against the exact language and acceptance criteria in `FULL_PLAN.md`:

1. **Architecture and operation routing (FULL_PLAN sections 5–5.4):** finish the capability-to-operation routing and lazy engine activation. The bounded worker protocol and child exchange are foundations only. Build the family worker executables, structured error/progress/result flows, cancellation/deadlines, worker lifecycle, restricted temporary workspaces, and platform-specific isolation. Keep the GUI responsive and prevent worker crashes from taking down the app.
2. **Required processing engines (sections 6 and 7):** resolve the specified PDF, OCR, image, archive, media, barcode, text, networking, and optional local-AI integrations. Provide the actual engines where the plan requires them; where a dependency is intentionally optional, disclose it and report unavailable coverage instead of simulating it.
3. **Build/dependency foundation (sections 3–3.6):** reconcile the pinned C++20, FLTK 1.4.5, CMake, vcpkg, compiler, and platform requirements. Add repository build presets and preserve the repo's pinned dependency policy. Do not modify a user's global compiler/toolchain setup.
4. **CI and packaging (FULL_PLAN build/packaging requirements):** author Windows, macOS, and Linux CI jobs, platform packaging, CPack integration, release metadata, and install/uninstall behavior after dependencies and builds are source-complete. Keep platform-specific limitations explicit.
5. **Licenses and supply chain:** complete the exact dependency version/license inventory and third-party notices, and implement the dependency/SBOM tool against the resolved dependency graph. Do not use preliminary or guessed license claims as final evidence.
6. **Desktop product behavior:** complete the native FLTK shell, capability-specific workspaces, keyboard/accessibility behavior, high-DPI/resizing behavior, consistent result/progress/error surfaces, configuration and persistence behavior, safe recent-item/history policy, and first-run/optional-engine disclosures required by the plan.
7. **Resource budgets (sections 4 and 4.1–4.6):** implement lazy loading, bounded worker pools and memory controls before measuring. The idle memory and performance budgets require actual measurement only after the implementation gate and build are available; report measurements with method and platform, never estimates as measurements.
8. **Documentation and operational policy:** finish README, examples, contributor/security guidance, troubleshooting, dependency notices, and supported-format matrices. Keep every capability's documented limitations consistent with the implementation.

## Current source additions (not verified)

- `CMakePresets.json` now defines Debug, Release, sanitizer, Windows x64/ARM64, macOS Apple Silicon/Intel, and Linux x64/ARM64 presets, with matching build/test preset names. Cross-architecture presets still depend on an appropriate compiler/toolchain and need platform validation.
- Optional OCR source includes a versioned Tesseract worker/client, a `local-ocr` vcpkg feature, and a dedicated Debug configure/build/test preset; language data stays separate. Searchable PDF and Near-Duplicate Document Finder source paths now consume explicitly configured local OCR. The Screen-to-Table managed installed-pack consumer is being implemented; all execution checks remain deferred.
- Engine Manager source includes metadata inventory, a bounded versioned local JSON catalog decoder, explicit local install/removal plans, a local archive store, integrity/signature hooks, disk checks, dependency/platform handling, lazy activation leases, explicit catalog/key trust controls, and exact capability activation. Screen-to-Table consumer wiring is in progress; execution checks remain deferred.
- `CMakeLists.txt` now installs the desktop bundle/executables, public headers, documentation, and collected runtime dependencies, with platform-specific runtime paths and CPack ZIP/NSIS, DMG/TGZ, and TGZ/DEB/RPM generators.
- `.github/workflows/verify.yml` authors manual-only Windows/macOS/Linux build/test, sanitizer, formatting, and packaging jobs. Its `run_verification` input defaults to false to preserve the user's implementation-first gate. Do not dispatch it until every required feature and system requirement is implemented.
- Linux desktop entry, icon, AppStream metadata, AppImage/Flatpak source assets, and install rules are now authored. CPack outputs, dynamic dependency collection, uninstall behavior, package contents, code signing/notarization, and full license closure remain source-completion or platform-validation items.

## Final implementation gate

Before any test/build/verification execution, reconcile every capability and system requirement against its definition of done and update the tracker with only authored facts. Specifically confirm that:

- all required core, CLI, UI, engines, worker families, routing, build, CI, package, license, and documentation sources are written and registered;
- every required write workflow has explicit destinations, no-overwrite behavior, safe temporary cleanup, and output verification code;
- authored tests/fixtures cover critical behaviors and are registered, without being described as passed;
- privacy, consent, cancellation, partial coverage, limits, and unavailable engines are communicated honestly;
- no active agent owns a file that is about to be changed.

Only after these conditions are met may the verification phase begin: configure the supported build, resolve compile/integration issues, execute the registered tests, inspect actual outputs and UI behavior, review security/third-party licensing, measure resource budgets, and complete platform CI/package checks. Update statuses from observed results only.

## Completion report to the user

Report which implementation sources and integration points were completed, which requirements still block the gate, and whether execution checks were deferred. Do not call the project fully complete while any required implementation or system requirement remains outstanding.
