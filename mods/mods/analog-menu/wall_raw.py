#!/usr/bin/env python3
"""Make the raw wallpaper the djAI menu lays over the whole screen.

    python3 wall_raw.py HOME.jpg [OUT.rgb]

OUT.rgb (default: next to HOME.jpg) holds 1920 x 1080 pixels, 3 bytes each (R, G, B),
row by row: the picture exactly as the goggles show it on the home screen. The menu
cannot decode JPEG itself, so every home wallpaper needs this file beside it.

License: MIT.
"""
import os
import sys

W, H = 1920, 1080


def make(src: str, out: str) -> None:
    from PIL import Image, ImageOps
    with Image.open(src) as im:
        im = im.convert("RGB")
        if im.size != (W, H):
            im = ImageOps.fit(im, (W, H), Image.LANCZOS)
        data = im.tobytes()
    assert len(data) == W * H * 3
    with open(out, "wb") as f:
        f.write(data)


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__.strip())
        return 2
    src = argv[1]
    out = argv[2] if len(argv) > 2 else os.path.splitext(src)[0] + ".rgb"
    make(src, out)
    print(f"{out}: {W}x{H} raw RGB")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
