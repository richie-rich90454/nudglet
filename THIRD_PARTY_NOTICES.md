# Third-party notices and dependency inventory

Nudglet does not currently vendor third-party source code, fonts, model weights, or binary engines. Development builds link against dependencies provided by the pinned vcpkg manifest. The repository-local vcpkg checkout and installed package files are generated outside source control.

| Dependency | Purpose | License | Version record |
|---|---|---|---|
| CLI11 | CLI argument parsing | BSD-3-Clause | Resolved by the pinned vcpkg baseline; the local vcpkg build has not been run yet. |
| libcurl | Explicit opt-in DOI resolution and URL accessibility checks | curl license (MIT-style) | Resolved by the pinned vcpkg baseline; the local manifest build has not been run yet. |
| nlohmann/json | Structured CLI output | MIT | Resolved by the pinned vcpkg baseline; the local vcpkg build has not been run yet. |
| spdlog | Diagnostic logging | MIT | Resolved by the pinned vcpkg baseline; the local vcpkg build has not been run yet. |
| Catch2 | Automated tests | BSL-1.0 | Resolved by the pinned vcpkg baseline; the local vcpkg build has not been run yet. |
| ICU | Unicode character properties, normalization, and confusable detection | Unicode-3.0 | Resolved by the pinned vcpkg baseline; the local manifest build has not been run yet. Include ICU's current license and third-party notices with binary distributions. |

Before distributing binaries, generate the exact dependency and license inventory from the resolved manifest, preserve each dependency's notices, record source revisions and build options, and audit transitive dependencies. No distribution-compliance claim is made here. FLTK, PDFium, OCR, image, archive, and media engines are not included in the current build.
