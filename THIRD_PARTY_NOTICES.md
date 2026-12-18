# Third-party notices and dependency inventory

Nudglet does not currently vendor third-party source code, fonts, model weights, or binary engines. Dependencies come from the pinned vcpkg manifest (baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b`), the repository-local FLTK overlay port, the source-built PDFium SDK, or packages discovered at configure time. The repository-local vcpkg checkout, installed package files, PDFium SDK artifacts, and license texts are generated outside source control and are not present in this repository.

This inventory records only evidence available in the repository. No distribution-compliance claim is made. The license-oriented summary is in [docs/LICENSES.md](docs/LICENSES.md).

## Inventory

"Required" means the build references the component unconditionally (vcpkg manifest entry and CMake `find_package`/link). "Optional" means a vcpkg feature, CMake option, or discovered package gates it. "Transitive" means it is pulled in by another dependency's port definition rather than declared by Nudglet.

| Component | Purpose | License | Where used | Required or optional | Version evidence |
|---|---|---|---|---|---|
| FLTK 1.4 (and FLUID) | Desktop GUI toolkit; FLUID generates `main_ui.cxx` | LGPL-2.0 with FLTK static-linking exception (FULL_PLAN sections 7.1 and 15.2 say "LGPLv2 with exceptions"; the overlay port installs upstream `COPYING`) | `Nudglet` desktop executable and desktop workspace tests (`fltk::fltk`); FLUID code generation | Required (manifest; `find_package(FLTK 1.4 CONFIG REQUIRED)`) | 1.4.5 (`third_party/vcpkg-overlay/fltk/vcpkg.json`) |
| CLI11 | CLI argument parsing | BSD-3-Clause (FULL_PLAN section 7.1) | `nudglet` CLI | Required | Resolved version not verified; earlier notice recorded 2.7.2 |
| spdlog | Diagnostic logging | MIT (FULL_PLAN section 7.1) | `nudglet` CLI | Required | Resolved version not verified; earlier notice recorded 1.17.0#1 |
| Catch2 | Automated tests | BSL-1.0 (FULL_PLAN section 7.1); earlier notice also recorded BSD-3-Clause | All test executables (`Catch2::Catch2WithMain`) | Required when `NUDGLET_BUILD_TESTS` is on | Resolved version not verified; earlier notice recorded 3.16.1 |
| SQLite (`sqlite3`) | Local storage (FULL_PLAN section 7.1) | Public domain (FULL_PLAN section 7.1) | Linked into `Nudglet` (`SQLite::SQLite3`); no `#include <sqlite3.h>` or SQLite API reference was found in repository source | Required by the build (`find_package(SQLite3 REQUIRED)` and link) | Resolved version not verified |
| PDFium | PDF rendering and text extraction in an isolated worker | Apache-2.0 (FULL_PLAN section 7.2) plus third-party components under their own licenses, collected in the SDK `licenses/` directory | `nudglet-worker-pdf` and its clients in `nudglet_platform`, desktop, and CLI PDF workflows | Optional at configure time (`NUDGLET_BUILD_PDFIUM_WORKER`; SDK must be built from pinned source) | Revision `589fed6554c785b8521e23162e071210ccdbe268` (`third_party/pdfium/REVISION.json`); dependency revisions are resolved at build time and recorded in the SDK metadata |
| qpdf | PDF structural inspection and content-preserving operations | Apache-2.0 (FULL_PLAN section 7.2; earlier notice) | `nudglet_core`, `nudglet_platform` (`qpdf::libqpdf`) | Required | Resolved version not verified |
| zlib | Lossless compression for raster-PDF image streams | Zlib (FULL_PLAN section 7.2) | `nudglet_core`, `nudglet_platform`, tests (`ZLIB::ZLIB`); also a FLTK overlay dependency | Required | Resolved version not verified |
| PoDoFo | Isolated searchable-PDF text-layer writer | MPL-2.0 selected from upstream `LGPL-2.0-or-later OR MPL-2.0` (FULL_PLAN section 15.4); earlier notice recorded MIT, Apache-2.0, and BSD-3-Clause components in the package | `nudglet-worker-searchable-pdf` | Optional (vcpkg feature `searchable-pdf`; `NUDGLET_ENABLE_PODOFO_WORKER`; `find_package(podofo 1.1.3 EXACT CONFIG QUIET)`) | 1.1.3 (`CMakeLists.txt` EXACT requirement; earlier notice) |
| Tesseract | Isolated local OCR worker; language data is caller-selected from a local tessdata directory | Apache-2.0 (FULL_PLAN section 7.2) | `nudglet-worker-ocr`; screen-to-table OCR source | Optional (vcpkg features `local-ocr` and `searchable-pdf`; `NUDGLET_ENABLE_TESSERACT_WORKER`) | Resolved version not verified |
| Leptonica | Image processing for Tesseract | BSD-style (FULL_PLAN section 7.2); exact SPDX identifier unresolved | Transitive through Tesseract (OCR worker only) | Transitive when Tesseract is built | Resolved version not verified |
| OpenCV (`opencv4`) | Isolated face-count worker (`core`, `imgproc`, `objdetect`) | Apache-2.0 (FULL_PLAN section 7.3) | `nudglet-worker-face-detection` | Optional (vcpkg feature `local-face-detection`; `NUDGLET_ENABLE_OPENCV_FACE_WORKER`) | Resolved version not verified |
| ZXing-C++ (`nu-book-zxing-cpp`) | Barcode and QR decoding/encoding | Apache-2.0 (FULL_PLAN section 7.4) | `nudglet_core` (`ZXing::ZXing`) | Required | Resolved version not verified |
| libarchive | Streaming archive inspection, integrity checks, and selective extraction | BSD-2-Clause (FULL_PLAN section 7.5); retain component notices from upstream `COPYING` | `nudglet_core`, `nudglet-worker-archive` (`LibArchive::LibArchive`) | Required | Resolved version not verified; earlier notice recorded 3.8.9 |
| nlohmann/json | Structured CLI output, worker protocol, JSON diagnostics | MIT (FULL_PLAN section 7.6) | `nudglet_core`, `nudglet_platform`, workers, CLI, desktop, tests | Required | Resolved version not verified; earlier notice recorded 3.12.0#2 |
| yaml-cpp | YAML parsing and canonicalization | MIT (FULL_PLAN section 7.6) | `nudglet_core` | Required | Resolved version not verified; earlier notice recorded 0.9.0#1 |
| toml++ | TOML parsing and canonicalization | MIT (FULL_PLAN section 7.6) | `nudglet_core` | Required | Resolved version not verified; earlier notice recorded 3.5.1 |
| pugixml | XML parsing and canonicalization | MIT (FULL_PLAN section 7.6) | `nudglet_core` | Required | Resolved version not verified; earlier notice recorded 1.16 |
| RE2 | Bounded regular-expression matching and replacement previews | BSD-3-Clause (FULL_PLAN section 7.6) | `nudglet_core` (`re2::re2`) | Required | Resolved version not verified; earlier notice recorded 2025-11-05 |
| Abseil | C++ utility dependency of RE2 | Apache-2.0 (earlier notice) | Transitive through RE2 | Transitive | Resolved version not verified; earlier notice recorded 20260107.1#3 |
| c-ares | Explicit-consent asynchronous DNS queries | MIT (FULL_PLAN section 7.7) | `nudglet_core` (`c-ares::cares`) | Required | Resolved version not verified; earlier notice recorded 1.34.9 |
| libcurl (`curl`) | Opt-in DOI/URL checks and TLS handshake for DNS/TLS diagnosis | curl license (FULL_PLAN section 7.7); earlier notice also recorded ISC and BSD-3-Clause components | `nudglet_core`, `nudglet-worker-network` | Required (manifest with the `openssl` feature) | Resolved version not verified; earlier notice recorded 8.23.0 |
| OpenSSL | TLS certificate verification, chain inspection, hashing, and local transport crypto | Apache-2.0 (FULL_PLAN section 7.7) | `nudglet_core`, `nudglet_platform`, tests | Required | Resolved version not verified; earlier notice recorded 3.5.10 |
| FFmpeg (avcodec, avformat, swresample, swscale) | Media and image decoding, encoding, and inspection | LGPL or GPL depending on the resolved build (FULL_PLAN section 7.8); exact license configuration unresolved | `nudglet_core`, `nudglet` CLI, `Nudglet` desktop, tests | Required (manifest) | Resolved version not verified |
| whisper.cpp | Optional local speech recognition | MIT (FULL_PLAN section 7.8); retain upstream and ggml notices | `nudglet_core` when found (`NUDGLET_HAS_WHISPER`) | Optional (not in the manifest; `find_package(whisper CONFIG QUIET)`, option defaults to ON) | Version, source revision, and build options unresolved |
| ICU | Unicode properties, normalization, charset conversion, and detection | Unicode-3.0 (earlier notice) | `nudglet_core`, `nudglet-worker-network` (`ICU::uc`, `ICU::i18n`) | Required | Resolved version not verified; earlier notice recorded 79.1 |
| libjpeg-turbo | JPEG support for FLTK | BSD-style / IJG (FULL_PLAN section 7.3) | Transitive through the FLTK overlay port | Transitive | Resolved version not verified |
| libpng | PNG support for FLTK | libpng license (FULL_PLAN section 7.3) | Transitive through the FLTK overlay port | Transitive | Resolved version not verified |
| freetype | Font rendering for FLTK | Not documented in the repository | Transitive through the FLTK overlay port | Transitive | Resolved version not verified |
| fontconfig | Font discovery for FLTK on non-macOS platforms | Not documented in the repository | Transitive through the FLTK overlay port (`!osx`) | Transitive | Resolved version not verified |
| dbus | Linux desktop integration (Wayland capture portal) | Not documented in the repository | `nudglet_platform` on Linux when available | Platform dependency (manifest entry for Linux; CMake lookup is QUIET) | Resolved version not verified |
| pipewire | Linux Wayland screen capture | Not documented in the repository | `nudglet_platform` on Linux when available | Platform dependency (manifest entry for Linux; CMake lookup is QUIET) | Resolved version not verified |
| X11 | Linux X11 scrolling capture | Not documented in the repository | `nudglet_platform` on Linux when found | Optional system library (`find_package(X11 QUIET)`); not in the vcpkg manifest | System version |

## Planned dependencies not referenced by the build

The following appear only in the FULL_PLAN recommendation tables. No manifest entry, `find_package`, include, or link reference was found in the repository, so they are not part of the current build or packaging inventory.

| Component | FULL_PLAN purpose | FULL_PLAN license |
|---|---|---|
| Exiv2 | Image metadata | GPL-2.0-or-later |
| utf8proc | Unicode normalization | MIT |
| libwebp | WebP processing | BSD-3-Clause |
| libtiff | TIFF processing | BSD-style |
| libheif | HEIF/HEIC support | LGPL-3.0-or-later / GPL-2.0-or-later, depending on release terms |
| libzip | Specialized ZIP operations | BSD-3-Clause |
| standalone Asio | Asynchronous networking | Boost Software License |
| llama.cpp | Optional local inference | MIT |
| ONNX Runtime | Optional model execution | MIT |

WebP, TIFF, and HEIF parsing in the current source is implemented by Nudglet's own bounded parsers or through FFmpeg codecs; no direct libwebp, libtiff, or libheif include was found. Whether the resolved FFmpeg build links any of them is unresolved.

## Build, CI, and packaging tools (not distributed)

These are used to build or package but are not part of the shipped application. They are outside the runtime inventory.

| Tool | Purpose | License |
|---|---|---|
| CMake | Build configuration | BSD-3-Clause (FULL_PLAN section 7.1) |
| Ninja | Build execution | Apache-2.0 (FULL_PLAN section 7.1) |
| vcpkg | Dependency management | MIT (FULL_PLAN section 7.1) |
| clang-format | Formatting check in `verify.yml` | Not documented in the repository |
| NSIS | Windows installer generation in `verify.yml` | Not documented in the repository |
| rpm build tooling | Linux RPM generation in `verify.yml` | Not documented in the repository |
| Python 3.12.10 | PDFium SDK packaging in `pdfium-sdk.yml` | Not documented in the repository |
| GitHub Actions (`checkout`, `setup-python`, `upload-artifact`, `download-artifact`) | CI automation | Not documented in the repository |

## Unresolved items

| Item | Why unresolved | Exact evidence needed |
|---|---|---|
| Resolved version of every vcpkg port | The pinned vcpkg checkout and installed tree are generated outside source control and are absent here. Version numbers in this file for vcpkg ports are prior records, not verified here. | `vcpkg list` output or `.tools/vcpkg/installed/<triplet>/share/<port>/vcpkg.spdx.json` and `copyright` files from the resolved install; or `ports/<port>/vcpkg.json` at baseline `d7174ea7ca8398c3aa270ce7d8e48470913fd71b` |
| FFmpeg license configuration and codec closure | The vcpkg port selects codecs and may enable GPL parts; the repository records only "LGPL/GPL depending on build". | The resolved FFmpeg `configure` flags, `--enable-gpl`/`--enable-version3` state, linked codec libraries, and the installed `copyright` file |
| FFmpeg transitive dependencies (including possible libwebp, libtiff, libheif, and others) | The vcpkg dependency closure is resolved at install time. | Installed-tree dependency list and `copyright` files for the FFmpeg port and each linked codec library |
| Tesseract, Leptonica, PoDoFo, OpenCV, PDFium, and whisper.cpp transitive notices | Only PoDoFo 1.1.3 and PDFium's pinned revision are recorded; the full closures are not in the repository. | Installed `share/<port>/copyright` files; PDFium SDK `licenses/` and `metadata/dependency-revisions.txt`; whisper.cpp and ggml source revisions |
| PDFium third-party licenses | The SDK collects notices from the pinned PDFium checkout and its dependencies at build time; no artifact is checked in. | `build/pdfium-sdk/artifacts/<platform>-<arch>/licenses/`, `metadata/dependency-revisions.txt`, and `SHA256SUMS` |
| FLTK license metadata | The overlay `vcpkg.json` declares `"license": null`; the upstream license text is installed by the port from `COPYING`. | FLTK 1.4.5 `COPYING` and the exception text; confirm the static-linking exception applies to the shipped static build |
| SQLite actual use | SQLite is required and linked into `Nudglet`, but no source include or API call was found. | A source consumer, or confirmation that the link is currently unnecessary |
| dbus, pipewire, X11, freetype, and fontconfig licenses | Not documented in the repository. | The corresponding upstream license/copyright files or the installed/system package metadata |
| Leptonica license identifier | FULL_PLAN says only "BSD-style". | Leptonica `COPYING` from the resolved package |
| whisper.cpp version, revision, and build options | It is discovered at configure time and is not pinned by the repository. | Installed whisper CMake package/config, source revision, and build options |
| OCR language data and model licenses | Tessdata and Whisper models are caller-selected local data and are never downloaded by Nudglet. | The license of each distributed language/model file |
| Static versus dynamic linkage for LGPL components (FLTK, PoDoFo, FFmpeg) | The overlay forces a static FLTK build; the other resolved triplets are not recorded here. | Resolved triplet linkage, installed binaries, and relocation/relinking obligations for each distribution |
| CI-only tool licenses | clang-format, NSIS, rpm tooling, and the Python runtime are not documented in the repository. | Their upstream license files for the versions installed by the workflows |

## Distribution notes

Before distributing binaries, generate the exact dependency and license inventory from the resolved manifest, preserve each dependency's notices, record source revisions and build options, and audit transitive dependencies. The PDFium SDK install copies its collected notices to `share/licenses/Nudglet/pdfium`; the PoDoFo worker install copies the package `copyright` file to `share/licenses/Nudglet/podofo`; `LICENSE`, this file, `README.md`, and `docs/` are installed as documentation. Other vcpkg license files remain in the generated install tree and must be collected for distribution.
