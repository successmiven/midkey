"""Generate the MidKey application icon (multi-resolution Windows .ico).

Usage: python tools/make_icon.py
Requires Pillow. Draws at 4x and downsamples for clean antialiasing.
"""

from pathlib import Path
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "src" / "app.ico"
SCALE = 4
SIZE = 256 * SCALE

ACCENT = (184, 67, 36, 255)
ACCENT_DARK = (162, 56, 29, 255)
WHITE = (255, 251, 246, 255)


def s(value: float) -> int:
    return int(round(value * SCALE))


def rounded(draw: ImageDraw.ImageDraw, box, radius, fill):
    draw.rounded_rectangle(
        [s(box[0]), s(box[1]), s(box[2]) - 1, s(box[3]) - 1],
        radius=s(radius),
        fill=fill,
    )


def main() -> None:
    img = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)

    # Rounded app tile. The inset keeps the silhouette clean at 16 px.
    rounded(draw, (16, 16, 240, 240), 58, ACCENT)

    # Mouse body: white capsule.
    rounded(draw, (78, 40, 178, 208), 50, WHITE)
    # Top button seam.
    rounded(draw, (123, 40, 133, 78), 5, ACCENT)
    # Scroll wheel, the one visual signal in the mark.
    rounded(draw, (111, 68, 145, 122), 17, ACCENT)

    base = img.resize((256, 256), Image.Resampling.LANCZOS)
    sizes = [(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (128, 128), (256, 256)]
    base.save(OUT, format="ICO", sizes=sizes)
    # Preview for docs / inspection.
    preview_dir = ROOT / "docs"
    preview_dir.mkdir(exist_ok=True)
    base.save(preview_dir / "icon-256.png")
    print(f"wrote {OUT} ({OUT.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
