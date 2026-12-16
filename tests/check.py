"""Inspect RGBA readbacks from tests/render.cpp, with the Pillow test dependency."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
from PIL import Image, ImageChops, ImageStat

for i in range(14):
    path = Path(f'.build/view{i}.rgba')
    image = Image.frombytes('RGBA',(960,540),path.read_bytes())
    image.save(path.with_suffix('.png'))
    stats = ImageStat.Stat(image)
    print(i, [round(n,1) for n in stats.mean], round(stats.stddev[0],2))
    assert stats.extrema[3] == (255,255)
    if i == 6:
        assert stats.extrema[0][1] <= 65, 'Clouds visible through foreground'
    else:
        assert stats.stddev[0] > 4, 'Unexpectedly uniform output'

    # Same cloud volume, opposite sun azimuths, ground shadows disabled.
    if i == 12:
        right = image.convert('L')
    if i == 13:
        left = image.convert('L')
        for a, b in ((left, right), (right, left)):
            assert sum(ImageChops.subtract(a, b).histogram()[50:]) > 10000, 'Weak directional cloud shading'
