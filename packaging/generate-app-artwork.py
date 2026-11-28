#!/usr/bin/env python3
"""Regenerate checked-in application artwork (development dependency: Pillow).

Run from any directory with Python 3 and Pillow. Application builds and installed
packages use the generated PNGs directly and do not need Pillow. The originals
remain untouched. Untagged source RGB values are interpreted as sRGB.
"""

import argparse
from io import BytesIO
from pathlib import Path

from PIL import Image, PngImagePlugin


ROOT = Path(__file__).resolve().parent.parent
RESOURCES = ROOT / "src" / "resources"
ICON_SIZES = (16, 24, 32, 48, 64, 128, 256, 512)


def png_bytes(image):
    metadata = PngImagePlugin.PngInfo()
    # PNG's standard sRGB chunk, perceptual rendering intent. Avoid timestamped
    # ICC profiles so regeneration is byte reproducible with the same Pillow.
    metadata.add(b"sRGB", b"\x00")
    output = BytesIO()
    image.save(output, format="PNG", pnginfo=metadata, compress_level=9)
    return output.getvalue()


def generated_artwork():
    with Image.open(RESOURCES / "app_icon.png") as source:
        icon = source.convert("RGBA")
    # Premultiplication avoids dark fringes where transparent pixels meet the
    # artwork. Fit proportionally on a square transparent canvas, without crop.
    for size in ICON_SIZES:
        scale = min(size / icon.width, size / icon.height)
        dimensions = (round(icon.width * scale), round(icon.height * scale))
        resized = icon.convert("RGBa").resize(
            dimensions, Image.Resampling.LANCZOS
        ).convert("RGBA")
        canvas = Image.new("RGBA", (size, size))
        canvas.paste(resized, ((size - resized.width) // 2,
                              (size - resized.height) // 2))
        yield RESOURCES / "app-icons" / f"linux-hardware-monitor-{size}.png", canvas

    with Image.open(RESOURCES / "app_preview.png") as source:
        if source.size != (1280, 960):
            raise ValueError("The splash source must remain 1280 x 960 (4:3)")
        splash = source.convert("RGBA")
    yield RESOURCES / "startup" / "app-preview.png", splash


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true",
                        help="verify checked-in assets without changing files")
    args = parser.parse_args()
    failures = []
    for path, image in generated_artwork():
        data = png_bytes(image)
        if args.check:
            if not path.exists() or path.read_bytes() != data:
                failures.append(str(path.relative_to(ROOT)))
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
    if failures:
        parser.exit(1, "Artwork needs regeneration:\n" + "\n".join(failures) + "\n")
    print("Application artwork verified." if args.check else "Application artwork generated.")


if __name__ == "__main__":
    main()
