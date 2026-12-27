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


def regression_panel(folder, soft_mix=False):
    """Keep native-pixel crops of the gated regions before pruning readbacks."""
    import numpy as np

    folder = Path(folder)
    rows = []

    def pair(label, case, a, b, width, x, y, gain=1):
        def crop(file):
            data = np.memmap(folder / case / (file + '.rgba'), np.uint8, 'r')
            rgb = data.reshape(-1, width, 4)[y:y+144, x:x+400, :3]
            return np.clip(rgb.astype('i2') * gain, 0, 255).astype('uint8')
        first, second = crop(a), crop(b)
        diff = np.abs(first.astype('i2') - second)
        rows.append((label, [first, second, np.minimum(diff * 4, 255).astype('uint8')]))

    pair('Pullback\n32 / 160 steps', 'zoom-continuity', 'zoom_1_32', 'zoom_1_160', 1280, 280, 22)
    pair('Horizon gap\n32 / 160 steps', 'horizon-gaps', 'gaps_32', 'gaps_160', 768, 180, 0)
    pair('Zoom grain\nSame pose', 'zoom-grain', 'grain_00', 'grain_03', 2560, 850, 1130)
    pair('Pan\nClear / uncovered', 'foreground-trails', 'trail_1', 'trail_2', 2560, 770, 720)
    pair('Low sun\nOne frame apart', 'horizon-descent', 'descent_27', 'descent_28', 2560, 1080, 90)
    pair('670 m bank\nZero / default', 'horizon-descent', 'low_air_1', 'low_air_3', 2560, 1040, 85)
    if soft_mix:
        for mode, title, gain in ((1, 'Opacity', 6), (3, 'Shadow', 3)):
            pair(f'{title} x{gain}\nDefault / mode 3', '', f'bank-shadow/bank_{mode}',
                 f'bank-shadow-mix/bank_{mode}', 1280, 390, 445, gain)

    panel(folder / 'review.png', 'Cape flight checks',
          'Native pixels. Each row names its pair. Motion and quality changes also appear in the difference.',
          ['First', 'Second', 'Absolute difference x4'], rows)
