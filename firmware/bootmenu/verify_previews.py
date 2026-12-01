#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check native and half-resolution PNGs from the host GOP harness."""

import argparse
import hashlib
import struct
import zlib
from pathlib import Path

CENTERS = (160, 480, 800, 1120, 1440)
OPTION_CENTERS = (376, 588, 800, 1012, 1224)
BLACK = (0, 0, 0)
FILL = (28, 28, 30)
RIM = (58, 58, 60)
SELECTED = (245, 245, 247)
UNSELECTED = (142, 142, 147)
HINT = (99, 99, 102)
# Decoded neutral v5 scanlines with the numeric countdown (five tiles: the
# Windows tile sits between Ubuntu and Options).
NEUTRAL_V5 = "0f9db38560b1bdb695cb0d7c1fa423940b3c38e395354501ac5e85f3e49e676d"


def decode(path, scale):
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    chunks = []
    pos = 8
    while pos < len(data):
        size, kind = struct.unpack_from(">I4s", data, pos)
        end = pos + 8 + size
        payload = data[pos + 8:end]
        crc, = struct.unpack_from(">I", data, end)
        assert crc == zlib.crc32(kind + payload), (path, kind)
        chunks.append((kind, payload))
        pos = end + 4
    assert [kind for kind, _ in chunks] == [b"IHDR", b"sRGB", b"IDAT", b"IEND"], path
    width, height, depth, color, comp, filtering, interlace = struct.unpack(">2I5B", chunks[0][1])
    assert (width, height, depth, color, comp, filtering, interlace) == (1600 * scale, 1068 * scale, 8, 2, 0, 0, 0)
    stride = 1 + width * 3
    raw = zlib.decompress(chunks[2][1])
    assert len(raw) == height * stride and not any(raw[::stride]), path
    return raw, width, height, stride


def verify(path, scale, selected, digest):
    raw, width, height, stride = decode(path, scale)
    digest.update(raw)

    def span(y, left, right):
        start = y * stride + 1
        return raw[start + 3 * left:start + 3 * right]

    def pixel(x, y):
        return tuple(span(y * scale, x * scale, x * scale + 1))

    def rows(box):
        left, top, right, bottom = (v * scale for v in box)
        for y in range(top, bottom):
            yield span(y, left, right)

    def colors(box):
        return {rgb for row in rows(box) for rgb in zip(row[0::3], row[1::3], row[2::3])}

    allowed = []

    def text(box, color, background=BLACK):
        used = colors(box)
        assert background in used and max(used) == color, (path, box, "text and background colors")
        assert len({c for c in used if background < c < color}) >= 12, (path, box, "text antialiasing")
        allowed.append(box)

    def card(box):
        left, top, right, bottom = box
        center = (left + right) // 2
        assert pixel(center, top - 1) == pixel(center, bottom) == BLACK, (path, box, "card extents")
        assert pixel(center, top) == pixel(center, bottom - 1) == RIM, (path, box, "card rim")
        assert pixel(center, top + 1) == pixel(center, bottom - 2) == FILL, (path, box, "card fill")
        assert pixel(left, top) == BLACK, (path, box, "rounded corner")
        assert len(colors((left, top, left + 16, top + 16))) >= 8, (path, box, "card antialiasing")
        allowed.append(box)

    def icon(center, top, background):
        box = (center - 72, top, center + 72, top + 144)
        data = list(rows(box))
        visible = [(x, y) for y, row in enumerate(data)
                   for x, rgb in enumerate(zip(row[0::3], row[1::3], row[2::3]))
                   if max(abs(a - b) for a, b in zip(rgb, background)) > 12]
        assert len(visible) > 2000 * scale ** 2, (path, center, "artwork")
        extent = max(max(axis) - min(axis) + 1 for axis in zip(*visible))
        assert 136 * scale <= extent <= 142 * scale, (path, center, "icon size", extent)
        allowed.append(box)
        return zlib.crc32(b"".join(data))

    artwork = {}
    if selected is None:
        icon(800, 296, BLACK)
        text((720, 468, 880, 502), SELECTED)
        card((310, 521, 442, 569))
        for x in OPTION_CENTERS:
            focused = x == OPTION_CENTERS[0]
            text((x - 48, 532, x + 48, 558), SELECTED if focused else UNSELECTED, FILL if focused else BLACK)
    else:
        card((selected - 104, 400, selected + 104, 634))
        assert pixel(selected - 104, 500) == pixel(selected + 103, 500) == RIM, (path, "card width")
        assert pixel(selected, 576) == FILL, (path, "card between icon and label")
        for x in CENTERS:
            focused = x == selected
            fingerprint = icon(x, 428, FILL if focused else BLACK)
            if not focused:
                artwork[x] = fingerprint
            text((x - 80, 578, x + 80, 613), SELECTED if focused else UNSELECTED, FILL if focused else BLACK)
        if selected == CENTERS[0]:
            # The timer paints a single centered digit above the progress line.
            text((795, 701, 805, 716), HINT)
            assert pixel(740, 733) == HINT and pixel(860, 733) == (36, 36, 38), (path, "countdown fill")
            allowed.append((716, 733, 884, 734))

    text((540, 1006, 1060, 1033), HINT)

    # The selected card, artwork and labels are the only painted areas, along with the timer and hint.
    bounds = sorted(tuple(v * scale for v in box) for box in allowed)
    for y in range(height):
        end = 0
        for left, top, right, bottom in bounds:
            if top <= y < bottom:
                assert not any(span(y, end, left)), (path, y, "black background")
                end = max(end, right)
        assert not any(span(y, end, width)), (path, y, "black background")
    print(f"PASS: {path.name} ({width}×{height}, black canvas, icons, highlight and antialiased text)")
    return artwork


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--neutral-exact", action="store_true", help="check decoded pixels against the v5 neutral renders")
    args = parser.parse_args()
    digest = hashlib.sha256()
    for scale, suffix in ((2, ".png"), (1, "-1600x1068.png")):
        reference = {}
        scenes = zip(
            ("macos", "hyperos", "ubuntu", "windows", "options", "options-sub"),
            (*CENTERS, None), strict=True
        )
        for scene, x in scenes:
            artwork = verify(args.directory / f"uefi-v5-{scene}{suffix}", scale, x, digest)
            for center, fingerprint in artwork.items():
                assert reference.setdefault(center, fingerprint) == fingerprint, (scene, center, "unselected icon changed")
    if args.neutral_exact:
        assert digest.hexdigest() == NEUTRAL_V5, \
            f"neutral preview pixels differ from the v5 reference (got {digest.hexdigest()})"
        print("PASS: all twelve neutral previews match the v5 reference pixel for pixel")


if __name__ == "__main__":
    main()
