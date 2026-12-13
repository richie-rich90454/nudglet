# Third-party notices and dependency inventory

Nudglet does not currently vendor third-party source code, fonts, model weights, or binary engines. Development builds link against dependencies provided by the pinned vcpkg manifest. The repository-local vcpkg checkout and installed package files are generated outside source control.

| Dependency | Purpose | License | Version record |
|---|---|---|---|
| CLI11 | CLI argument parsing | BSD-3-Clause | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 2.7.2; package install not yet verified. |
| libcurl | Explicit opt-in DOI and URL checks; TLS-only handshake for DNS/TLS diagnosis | curl, ISC, BSD-3-Clause | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 8.23.0 with the OpenSSL feature selected; package install not yet verified. |
| nlohmann/json | Structured CLI output and JSON diagnostics | MIT | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 3.12.0#2; package install not yet verified. |
| spdlog | Diagnostic logging | MIT | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 1.17.0#1; package install not yet verified. |
| Catch2 | Automated tests | BSL-1.0, BSD-3-Clause | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 3.16.1; package install not yet verified. |
| ICU | Unicode properties, normalization, charset conversion, and detection | Unicode-3.0 | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 79.1; package install not yet verified. Include ICU's current license and third-party notices with binary distributions. |
| c-ares | Explicit-consent asynchronous DNS record queries | MIT | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 1.34.9; package install and resolved source notices pending. |
| [libarchive](https://www.libarchive.org/) | Streaming archive inspection, integrity checks, and selective extraction | New BSD license; retain upstream component notices from `COPYING` | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: port 3.8.9; package install and resolved source notices pending. |
| OpenSSL | TLS certificate verification and chain inspection | Apache-2.0 | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 3.5.10; package install and resolved source notices pending. |
| yaml-cpp | YAML parsing and canonicalization | MIT | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 0.9.0#1; package install not yet verified. |
| toml++ | TOML parsing and canonicalization | MIT | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 3.5.1; package install not yet verified. |
| pugixml | XML parsing and canonicalization | MIT | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 1.16; package install not yet verified. |
| qpdf | PDF structural inspection and content-preserving operations | Apache-2.0 | Added as a vcpkg manifest dependency at the pinned repository baseline; exact resolved package version and notices remain to be captured from the installed dependency tree. |
| zlib | Lossless compression for raster-PDF image streams | zlib license | Added as a direct vcpkg manifest dependency; exact resolved package version and notices remain to be captured from the installed dependency tree. |
| RE2 | Bounded regular-expression matching and replacement previews | BSD-3-Clause | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 2025-11-05; package install not yet verified. |
| Abseil | RE2 transitive C++ utility dependency | Apache-2.0 | vcpkg baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`: 20260107.1#3; package install not yet verified. |
| whisper.cpp (optional) | Caller-selected local speech recognition; not downloaded or bundled by Nudglet | MIT; retain upstream and ggml dependency notices | Discovered only when `NUDGLET_ENABLE_WHISPER_CPP=ON` and an installed CMake package is available; exact source revision and build options must be recorded for each distribution. |
| Tesseract (optional) | Isolated local OCR worker; language data is selected from a local tessdata directory and is not downloaded | Apache-2.0; include Leptonica and other resolved transitive notices | Available through the vcpkg `local-ocr` feature; exact package version, dependency closure, source notices, and any independently installed traineddata license must be recorded for each distribution. |
| PoDoFo 1.1.3 (optional) | Isolated searchable-PDF text-layer writer | MPL-2.0 selected from upstream's `LGPL-2.0-or-later OR MPL-2.0` choice; the package also reports MIT, Apache-2.0, and BSD-3-Clause components | Available through the vcpkg `searchable-pdf` feature. Package copyright text is installed with the worker; exact transitive notices from the resolved package inventory must still be recorded for each distribution. |

Before distributing binaries, generate the exact dependency and license inventory from the resolved manifest, preserve each dependency's notices, record source revisions and build options, and audit transitive dependencies. No distribution-compliance claim is made here. The libarchive, c-ares, OpenSSL, and qpdf dependencies are selected for archive, network, and PDF support but are not yet installed in the current local dependency tree. FLTK is in the manifest; PDFium, optional OCR, image, and media engine artifact selection and packaging remain in progress.
