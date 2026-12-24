#!/usr/bin/env python3
"""Build the Android launcher icons from the Tekken: Dark Resurrection cover.

Usage:
    python tools/make_android_icon.py path/to/cover.jpg

The cover's PSP header is removed, the logo + Jin artwork is cropped to a
square, and the result is written to android/app/src/main/res as:

  * legacy square + round launcher bitmaps (mdpi .. xxxhdpi)
  * adaptive-icon foreground + background layers (108dp canvas)

Needs Pillow and numpy.
"""

from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

MASTER = 1024
# Black PSP banner at the top of the cover (468x800 source).
HEADER_HEIGHT = 38

# Adaptive icon composition: a crisp square of cover art, feathered into a
# blurred, enlarged copy of the same art so the launcher mask always has a
# full-bleed background and the logo stays inside the safe zone.
CORE_SIZE = 700
CORNER_RADIUS = 0.05
EDGE_FADE = 0.10
BG_ZOOM = 1.65
BG_FOCUS = (0.50, 0.52)
BG_BLUR = 26

DENSITIES = {
    "mdpi": 1.0,
    "hdpi": 1.5,
    "xhdpi": 2.0,
    "xxhdpi": 3.0,
    "xxxhdpi": 4.0,
}


def smoothstep(x: np.ndarray) -> np.ndarray:
    return x * x * (3.0 - 2.0 * x)


def cover_crop(src: Image.Image) -> Image.Image:
    """Drop the PSP header and crop a square from the top of the artwork.

    The square starts at the logo so both the title and Jin's upper body are
    part of the icon.
    """
    w, h = src.size
    if h - HEADER_HEIGHT < w:
        raise ValueError("source image is too short for the 1:1 cover crop")
    left = 0
    top = HEADER_HEIGHT
    return src.crop((left, top, left + w, top + w))


def make_core(cover: Image.Image, size: int = CORE_SIZE) -> Image.Image:
    """Crisp square artwork with rounded, softly feathered edges (RGBA)."""
    art = cover.resize((size, size), Image.Resampling.LANCZOS).convert("RGBA")

    # Rounded corners.
    rounded = Image.new("L", (size, size), 0)
    ImageDraw.Draw(rounded).rounded_rectangle(
        (0, 0, size - 1, size - 1), radius=int(size * CORNER_RADIUS), fill=255
    )

    # Fade the outer edge into the blurred backdrop so there is no hard tile.
    yy, xx = np.mgrid[0:size, 0:size].astype(np.float32)
    edge = np.minimum.reduce([xx, yy, size - 1 - xx, size - 1 - yy])
    fade = smoothstep(np.clip(edge / (size * EDGE_FADE), 0.0, 1.0))

    alpha = np.asarray(rounded, dtype=np.float32) / 255.0 * fade
    art.putalpha(Image.fromarray((alpha * 255.0 + 0.5).astype(np.uint8)))
    return art


def make_background(cover: Image.Image) -> Image.Image:
    """Enlarged, blurred copy of the cover that fills the whole adaptive canvas."""
    big_side = int(round(MASTER * BG_ZOOM))
    big = cover.resize((big_side, big_side), Image.Resampling.LANCZOS)

    focus_x = int(round(big_side * BG_FOCUS[0]))
    focus_y = int(round(big_side * BG_FOCUS[1]))
    left = min(max(focus_x - MASTER // 2, 0), big_side - MASTER)
    top = min(max(focus_y - MASTER // 2, 0), big_side - MASTER)
    bg = big.crop((left, top, left + MASTER, top + MASTER))
    return bg.filter(ImageFilter.GaussianBlur(BG_BLUR))


def circular(image: Image.Image) -> Image.Image:
    """Apply an anti-aliased circular alpha mask."""
    w, h = image.size
    ss = 4
    mask = Image.new("L", (w * ss, h * ss), 0)
    ImageDraw.Draw(mask).ellipse((0, 0, w * ss - 1, h * ss - 1), fill=255)
    mask = mask.resize((w, h), Image.Resampling.LANCZOS)
    out = image.convert("RGBA")
    out.putalpha(mask)
    return out


def resize(image: Image.Image, size: int) -> Image.Image:
    return image.resize((size, size), Image.Resampling.LANCZOS)


def write_png(image: Image.Image, path: Path, opaque: bool = False) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if opaque:
        image = image.convert("RGB")
    image.save(path, format="PNG", optimize=True)


def build(src_path: Path, res_dir: Path) -> None:
    src = Image.open(src_path).convert("RGB")
    cover = cover_crop(src)

    background = make_background(cover)

    # Foreground: the core centred on a transparent 1024px canvas.
    foreground = Image.new("RGBA", (MASTER, MASTER), (0, 0, 0, 0))
    core = make_core(cover)
    offset = (MASTER - CORE_SIZE) // 2
    foreground.alpha_composite(core, (offset, offset))

    # Opaque master for legacy launchers (pre-Android 8).
    legacy_master = background.convert("RGBA")
    legacy_master.alpha_composite(foreground)
    round_master = circular(legacy_master)

    for density, scale in DENSITIES.items():
        folder = res_dir / f"mipmap-{density}"
        legacy_px = int(round(48 * scale))
        adaptive_px = int(round(108 * scale))

        write_png(resize(legacy_master, legacy_px), folder / "ic_launcher.png", opaque=True)
        write_png(resize(round_master, legacy_px), folder / "ic_launcher_round.png")
        write_png(
            resize(background, adaptive_px),
            folder / "ic_launcher_background.png",
            opaque=True,
        )
        write_png(resize(foreground, adaptive_px), folder / "ic_launcher_foreground.png")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("source", type=Path, help="cover image (JPEG/PNG)")
    parser.add_argument(
        "--res-dir",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "android" / "app" / "src" / "main" / "res",
        help="Android res directory (default: %(default)s)",
    )
    args = parser.parse_args()
    build(args.source, args.res_dir)
    print(f"wrote launcher icons to {args.res_dir}")


if __name__ == "__main__":
    main()
