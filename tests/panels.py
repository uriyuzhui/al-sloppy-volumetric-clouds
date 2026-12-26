"""Labeled visual diagnostics. Keep every source pixel outside the text margins."""
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def font(size, bold=False):
    for family in (("segoeuib.ttf", "DejaVuSans-Bold.ttf") if bold else
                   ("segoeui.ttf", "DejaVuSans.ttf")):
        try:
            return ImageFont.truetype(family, size)
        except OSError:
            pass
    return ImageFont.load_default()


def panel(path, title, caption, columns, rows):
    """Rows contain (multiline label, list of equally sized RGB arrays)."""
    path = Path(path)
    h, w = rows[0][1][0].shape[:2]
    margin, gap, top = 20, 6, 118
    label, body, heading = font(17, True), font(16), font(24, True)
    left = max(132, int(max(label.getlength(line) for name, _ in rows
                            for line in name.splitlines())) + 34)
    width = left + (w + gap) * len(columns) - gap + margin
    out = Image.new("RGB", (width, top + len(rows) * (h + gap) + margin - gap), "#101b2c")
    draw = ImageDraw.Draw(out)
    draw.text((margin, 12), title, font=heading, fill="white")
    draw.text((margin, 50), caption, font=body, fill="#c4d3e6")
    for j, column in enumerate(columns):
        x = left + j * (w + gap)
        draw.rectangle((x, 83, x+w-1, top-6), fill="#243b54")
        draw.text((x+10, 85), column, font=label, fill="#8ae4d6")
    for i, (name, cells) in enumerate(rows):
        y = top + i * (h + gap)
        draw.multiline_text((margin, y+10), name, font=label, spacing=6, fill="#eff5fc")
        if len(cells) != len(columns):
            raise ValueError("Missing comparison cell")
        for j, cell in enumerate(cells):
            if cell.shape[:2] != (h, w):
                raise ValueError("Mixed panel dimensions")
            out.paste(Image.fromarray(cell), (left + j*(w+gap), y))
    path.parent.mkdir(parents=True, exist_ok=True)
    out.save(path, quality=95)
