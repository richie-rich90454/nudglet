# Third-party license inventory

Nudglet itself is licensed under GPL-3.0-only (`LICENSE`). This document summarizes the license identifiers recorded for third-party components and the obligations that follow from them. Purpose, usage, and version evidence are in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

No third-party license text is checked into this repository. vcpkg installs copyright files into the generated install tree; the PDFium SDK artifact carries the notices collected from its pinned source checkout; and PoDoFo's copyright file is installed next to the worker. All of them must be collected from a resolved build before distribution.

## Recorded license identifiers

Identifiers come from FULL_PLAN's dependency tables, the capability/worker documentation, or earlier notice records. They are not independently verified against upstream license texts in this repository.

| License identifier | Components recorded with it |
|---|---|
| Apache-2.0 | PDFium, qpdf, Tesseract, OpenCV, ZXing-C++, OpenSSL, Abseil |
| MIT | spdlog, nlohmann/json, yaml-cpp, toml++, pugixml, c-ares, whisper.cpp |
| BSD-3-Clause | CLI11, RE2; Catch2 (partly); libcurl (partly) |
| BSL-1.0 | Catch2 |
| BSD-2-Clause | libarchive; Leptonica (recorded as "BSD-style") |
| Zlib | zlib |
| curl | libcurl |
| Unicode-3.0 | ICU |
| Public domain | SQLite |
| MPL-2.0 | PoDoFo (selected from `LGPL-2.0-or-later OR MPL-2.0`) |
| LGPL-2.0 with FLTK exception | FLTK (exact SPDX expression to confirm from upstream `COPYING`) |
| LGPL or GPL (build-dependent) | FFmpeg |
| Not documented | dbus, pipewire, X11, freetype, fontconfig, libjpeg-turbo (recorded as BSD-style/IJG), libpng |

The planned-only dependencies in THIRD_PARTY_NOTICES.md (Exiv2, utf8proc, libwebp, libtiff, libheif, libzip, Asio, llama.cpp, ONNX Runtime) are not part of the current build and have no recorded license here beyond the FULL_PLAN table.

## Obligations by license family

These are general obligations, not a legal opinion.

- **Apache-2.0** (PDFium, qpdf, Tesseract, OpenCV, ZXing-C++, OpenSSL, Abseil): include the license text, retain copyright and attribution notices, and preserve any upstream `NOTICE` file. Record modifications to Apache-licensed files.
- **MIT** (spdlog, nlohmann/json, yaml-cpp, toml++, pugixml, c-ares, whisper.cpp): include the copyright notice and permission notice in distributed documentation or notices.
- **BSD-2-Clause / BSD-3-Clause** (libarchive, Leptonica, CLI11, RE2, parts of Catch2 and libcurl): include the copyright notice, conditions, and disclaimer. BSD-3-Clause additionally forbids using contributor names for endorsement.
- **BSL-1.0** (Catch2): include the license text with the distribution. Catch2 is test-only and should not be shipped.
- **Zlib** (zlib): include the copyright notice and the license's origin notice; do not misrepresent the origin of the software.
- **curl** (libcurl): include the curl license notice; the earlier notice also records ISC and BSD-3-Clause components that must be preserved.
- **Unicode-3.0** (ICU): include the Unicode license and notices. ICU also carries third-party data notices that must be collected from the package.
- **Public domain** (SQLite): no license notice is required, but attribution is customary.
- **MPL-2.0** (PoDoFo): include the license; make the source of MPL-covered files available, including modifications. PoDoFo's package also reports MIT, Apache-2.0, and BSD-3-Clause components whose notices must be retained.
- **LGPL-2.0 with FLTK exception** (FLTK): include the license and exception text. The FLTK build is static, so confirm the static-linking exception covers the distributed binary and preserve the ability to relink as the license requires.
- **LGPL/GPL** (FFmpeg): determine the actual configuration first. Include the corresponding source and notices, and keep GPL-only codecs out of an LGPL-compatible build. Codec and patent limitations must be documented separately.
- **LGPL components in isolated workers** (PoDoFo and any FFmpeg LGPL build): the worker executables are separately installed, but this does not by itself settle relinking or notice obligations.

## Distribution checklist

1. Resolve the exact vcpkg install tree and PDFium SDK artifact for each target.
2. Copy every `share/<port>/copyright` file and the PDFium `licenses/` tree into the packaged notices.
3. Record source revisions, build options, linkage, and modifications for every component.
4. Confirm FFmpeg's license configuration and codec closure before choosing LGPL or GPL terms.
5. Confirm FLTK's exception and static-linking obligations.
6. Keep test-only dependencies (Catch2) out of shipped artifacts.
7. Do not ship OCR language data or Whisper models without their own license review.
8. Re-run the inventory whenever the vcpkg baseline, overlay port, PDFium revision, or optional feature set changes.

Unresolved items and the evidence required to close them are listed in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md#unresolved-items).
