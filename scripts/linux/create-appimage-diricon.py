#!/usr/bin/env python3
"""Write the small PNG directory icon required by the AppImage AppDir format."""

from __future__ import annotations

import os
import struct
import sys
import zlib


SIZE = 256


def distance_to_segment_squared(px: float, py: float, ax: float, ay: float, bx: float, by: float) -> float:
    dx = bx - ax
    dy = by - ay
    length_squared = dx * dx + dy * dy
    if length_squared == 0:
        return (px - ax) ** 2 + (py - ay) ** 2
    projection = max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / length_squared))
    nearest_x = ax + projection * dx
    nearest_y = ay + projection * dy
    return (px - nearest_x) ** 2 + (py - nearest_y) ** 2


def inside_rounded_rectangle(x: float, y: float) -> bool:
    left = 14.0
    top = 14.0
    right = SIZE - 14.0
    bottom = SIZE - 14.0
    radius = 50.0
    nearest_x = min(max(x, left + radius), right - radius)
    nearest_y = min(max(y, top + radius), bottom - radius)
    return (x - nearest_x) ** 2 + (y - nearest_y) ** 2 <= radius * radius


def png_chunk(kind: bytes, payload: bytes) -> bytes:
    body = kind + payload
    return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)


def make_pixels() -> bytes:
    rows = bytearray()
    stroke_radius_squared = 29.0 * 29.0
    segments = (
        (82.0, 174.0, 82.0, 82.0),
        (82.0, 82.0, 174.0, 174.0),
        (174.0, 174.0, 174.0, 82.0),
    )
    for y in range(SIZE):
        rows.append(0)
        for x in range(SIZE):
            sample_x = x + 0.5
            sample_y = y + 0.5
            if not inside_rounded_rectangle(sample_x, sample_y):
                rows.extend((0, 0, 0, 0))
                continue
            on_mark = any(
                distance_to_segment_squared(sample_x, sample_y, ax, ay, bx, by) <= stroke_radius_squared
                for ax, ay, bx, by in segments
            )
            rows.extend((98, 228, 193, 255) if on_mark else (23, 36, 58, 255))
    return bytes(rows)


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: create-appimage-diricon.py OUTPUT.png", file=sys.stderr)
        return 2
    output = os.path.abspath(sys.argv[1])
    if os.path.lexists(output):
        print(f"Refusing to replace existing icon: {output}", file=sys.stderr)
        return 2
    os.makedirs(os.path.dirname(output), exist_ok=True)
    image_header = struct.pack(">IIBBBBB", SIZE, SIZE, 8, 6, 0, 0, 0)
    encoded = b"\x89PNG\r\n\x1a\n"
    encoded += png_chunk(b"IHDR", image_header)
    encoded += png_chunk(b"IDAT", zlib.compress(make_pixels(), level=9))
    encoded += png_chunk(b"IEND", b"")
    with open(output, "xb") as image_file:
        image_file.write(encoded)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
