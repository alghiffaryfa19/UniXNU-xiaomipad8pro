#!/usr/bin/env python3
"""Generate an optional local CustomBootLogo.h (RGB24 array) for Mu-Silicium BootManager.c.

The output header is ephemeral and private to local builds (never committed to the repo).
"""
import argparse
from pathlib import Path
from PIL import Image, ImageDraw


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--input", required=True, help="Input image path (PNG/JPG/WEBP)")
    ap.add_argument("--output", required=True, help="Output C header path (CustomBootLogo.h)")
    ap.add_argument("--size", type=int, default=360, help="Square pixel dimension (default 360)")
    ap.add_argument("--circle-mask", action="store_true",
                    help="Tightly crop non-black circle and apply anti-aliased #000000 circular mask")
    args = ap.parse_args()

    im = Image.open(args.input).convert("RGB")
    w, h = im.size
    if args.circle_mask:
        px = im.load()
        minx, miny, maxx, maxy = w, h, 0, 0
        for y in range(h):
            for x in range(w):
                r, g, b = px[x, y]
                if r > 18 or g > 18 or b > 18:
                    if x < minx:
                        minx = x
                    if x > maxx:
                        maxx = x
                    if y < miny:
                        miny = y
                    if y > maxy:
                        maxy = y
        if maxx > minx and maxy > miny:
            side = max(maxx - minx + 1, maxy - miny + 1)
            cx = (minx + maxx) / 2.0
            cy = (miny + maxy) / 2.0
            x0 = max(0, int(round(cx - side / 2.0)))
            y0 = max(0, int(round(cy - side / 2.0)))
            x1 = min(w, x0 + side)
            y1 = min(h, y0 + side)
            im = im.crop((x0, y0, x1, y1))
            cw, ch = im.size
            mask = Image.new("L", (cw * 4, ch * 4), 0)
            draw = ImageDraw.Draw(mask)
            pad = 4
            draw.ellipse([pad, pad, cw * 4 - pad - 1, ch * 4 - pad - 1], fill=255)
            mask = mask.resize((cw, ch), Image.Resampling.LANCZOS)
            black = Image.new("RGB", (cw, ch), (0, 0, 0))
            im = Image.composite(im, black, mask)

    sz = args.size
    if im.size != (sz, sz):
        im = im.resize((sz, sz), Image.Resampling.LANCZOS)
    if args.circle_mask:
        # Re-apply crisp final circular edge at target size so outer corners are exact (0,0,0)
        mask = Image.new("L", (sz * 4, sz * 4), 0)
        draw = ImageDraw.Draw(mask)
        draw.ellipse([2, 2, sz * 4 - 3, sz * 4 - 3], fill=255)
        mask = mask.resize((sz, sz), Image.Resampling.LANCZOS)
        black = Image.new("RGB", (sz, sz), (0, 0, 0))
        im = Image.composite(im, black, mask)

    raw = im.tobytes()
    assert len(raw) == sz * sz * 3

    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        "/* Auto-generated local boot splash logo (do not commit). */",
        "#ifndef PIANO_CUSTOM_BOOT_LOGO_HEADER_INCLUDED",
        "#define PIANO_CUSTOM_BOOT_LOGO_HEADER_INCLUDED",
        "#define PIANO_CUSTOM_BOOT_LOGO 1",
        f"#define PIANO_CUSTOM_BOOT_LOGO_W {sz}u",
        f"#define PIANO_CUSTOM_BOOT_LOGO_H {sz}u",
        "STATIC CONST UINT8 mPianoCustomBootLogoRgb[] = {",
    ]
    for i in range(0, len(raw), 18):
        chunk = raw[i : i + 18]
        lines.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    lines.append("#endif")
    out.write_text("\n".join(lines) + "\n", encoding="ascii")
    print(f"wrote {out} ({sz}x{sz}, {len(raw)} bytes RGB24)")


if __name__ == "__main__":
    main()
