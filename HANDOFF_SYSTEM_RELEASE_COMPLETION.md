# Handoff: System, Packaging, and Release Completion

## Objective

Complete the application-level requirements in `FULL_PLAN.md` and the environment/system sections of `IMPLEMENTATION_STATUS.md`, while preserving the user’s implementation-before-verification gate.

## Sequencing gate

Do not run configuration, dependency installation, builds, tests, static analysis, formatters, linters, package generation, or release verification until all tool implementations and required system code are authored. Authored test sources, presets, and disabled/manual workflow definitions are allowed. The current `.github/workflows/verify.yml` is manual and defaults to `run_verification=false`; preserve that behavior until the user’s source-completion gate opens.

## Existing foundation and limitations

Source has been authored for CMake install metadata/runtime collection, host-gated platform presets, a sanitizer preset, and manual platform build/test/format/package jobs. None of these additions have been executed in the current authorized source-only phase. CPack source configuration is not proof that packages are valid.

Remaining system-level items include:

- Typed worker-family routing and a CMake-registered private temporary workspace now exist for the concrete PDFium, Tesseract, OpenCV face-count, and PoDoFo workers. The workspace enforces restricted permissions/ACLs, contained generated paths, RAII cleanup, and bounded cleanup reporting, but current worker clients are not yet routed through it. PDF operation consumers and comprehensive platform sandbox policies remain; the helper does not isolate a worker from the same user's other filesystem access, and Windows cleanup retains same-user path-based race limitations.
- Engine Manager core and authored coverage source for local catalog inventory, explicit license/checksum/signature/disk-space plans, removal, and lazy activation. A trusted catalog source, concrete transactional `EngineStore`, installed inventory, UI, and actual dependency activation remain.
- Runtime language data, bundled font resources, dependency notices for optional workers, and truthful installed-provider discovery and coverage disclosures.
- Exact resolved dependency versions, transitive license/notice closure, and reproducible dependency provenance; `THIRD_PARTY_NOTICES.md` is preliminary.
- Configuration/persistence, recent items, application logging, accessibility/keyboard shortcuts/high-DPI behavior, and capability-specific desktop UI coverage.
- Complete package inventories and runtime dependency closure; Linux AppImage/Flatpak workflows; Windows/macOS signing and notarization; artifact checksums/provenance.
- Release-build memory/performance measurements and any missing C++ formatting/static-analysis configuration.

## Safe integration process

Inspect the shared worktree and current live agent ownership first. Preserve all existing modifications. Complete implementation and authored coverage sources before asking to open the verification gate. Do not change global toolchains or install packages as an unrequested side effect. Make no compliance, signing, rendering, OCR, or performance claim without implementation evidence.

## Required final handoff

Record which system requirements are implemented, which are blocked by missing provider/toolchain support, what is explicitly optional, what package and platform variants are configured, and what remains for final verification. Do not claim release readiness until the later authorized verification and artifact review are complete.
