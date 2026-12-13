# Handoff: Animated Image Integrity Doctor (#28)

## Scope implemented

The feature is a read-only C++20 core inspection API, bounded local-file decoder, isolated CLI registration module, authored Catch2 tests, CLI workflow script, dedicated native paged findings/frame review, CMake source/test/dashboard registration, and README usage entry.

- Core API: `core/include/nudglet/diagnostics/animated_image_integrity.h` and `core/src/diagnostics/animated_image_integrity.cpp`.
- CLI module: `app/cli/animated_image_integrity_command.h` and `.cpp`.
- Tests: `tests/animated_image_integrity_test.cpp` and `tests/animated_image_integrity_cli_test.cmake`.
- CMake contains the core/test/CLI sources and CLI CTest workflow entry.

## Behavior

- GIF parser checks logical canvas, global/local palettes, GCE delay/disposal/transparency, palette-index range, application loop extension, block boundaries, LZW data sub-block boundaries, and trailer.
- APNG parser checks PNG chunk bounds and CRCs, IHDR/acTL/fcTL/fdAT order, sequence numbers, frame rectangles, delay fractions, blend/disposal operations, declared count, and play count.
- Animated WebP parser checks RIFF boundaries, VP8X animation flag, ANIM loop metadata, ANMF rectangles/durations/flags, nested frame chunks, and image payload presence.
- Transparency checks cover GIF palette indices, APNG color type/PLTE/tRNS consistency, and WebP alpha flags/frame payloads.
- Duplicate encoded frames are exact compressed-payload matches. The local file overload feeds the same bounded input bytes to FFmpeg, converts decoded frames to RGBA8, and flags equal SHA-256 fingerprints only when output geometry equals the full canvas.
- Hard limits: input 64 MiB, 4096 frames, 100,000 chunks, 16 million pixels per frame, and 128 million decoded pixels total by default. The command permits lower frame and pixel limits.
- The local-file reader opens a bounded ordinary file by native no-follow handle/descriptor, rejects final symlinks/reparse points and Windows UNC/unclassified/network drives, and checks identity, size, and modification metadata after reading. POSIX network-mounted filesystems cannot be portably classified. The desktop review hides paths, supports cancellation, and shows paged findings or frame timing/disposal/blend/palette/transparency/payload details; it never writes or repairs data.
- The tool never writes or repairs source data. Unsupported static PNG/WebP and unrelated image formats return an explicit unsupported error.

## CLI integration status

Root has integrated the #28 module into `app/cli/main.cpp` and registered its capability descriptor. The standalone module hook used there is:

```cpp
#include "animated_image_integrity_command.h"
```

and call:

```cpp
register_animated_image_integrity_command(image_command, operation_exit_code);
```

near the other image capability registrations, where `image_command` is the existing image subcommand pointer. No further main-file integration is outstanding.

## Manual review still due after all requested tool implementations

No build, test, configure, formatter, linter, or verification command was run, per the active instruction. After the user’s all-tools implementation gate is met, a later agent should inspect FFmpeg custom-AVIO ownership and GIF/APNG/WebP parser edge cases, then run the authored tests and exercise the native workspace. UI-specific coverage remains open.
