"""Inspect the RSS flight sequences captured by tests/render.cpp."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import gaussian_filter, map_coordinates


def edge(frame):
    return np.percentile(np.hypot(*np.gradient(gaussian_filter(frame, 1))), 99)


def inspect_edge(path):
    # Profile the same bright crown as the camera turns. Smooth only
    # for measurement so isolated highlights cannot count as an edge.
    frames = np.memmap(path, np.uint8, 'r', shape=(18, 640, 1280, 4))
    luma = np.array([.21, .72, .07], dtype='f')
    widths, bands = [], []
    for frame in frames:
        y = gaussian_filter(frame[:, :560, :3] @ luma, 2)
        lo = (y > 105).argmax(axis=0)
        hi = (y > 215).argmax(axis=0)
        valid = (lo > 0) & (hi > lo)
        assert valid.mean() > .8, 'Close cloud edge missing'
        widths.append(np.median((hi-lo)[valid]))
        rows = y[490:].mean(axis=1)
        bands.append(np.max(np.abs(np.diff(rows))))
    print(path, 'median edge width and peak row change', np.median(widths), round(max(bands), 2))
    assert np.median(widths) < 22, 'Close cloud edge softened'
    assert max(bands) < 2, 'Horizontal discontinuity inside foreground cloud'


def inspect_grazing(path):
    # Track an 80 px strip through the pitch sweep. Horizontal second
    # differences pick up isolated speckles. Check contrast separately
    # so smoothing away the entire bank cannot pass the noise test.
    frames = np.memmap(path, np.uint8, 'r', shape=(48, 640, 1280, 4))
    luma = np.array([.21, .72, .07], dtype='f')
    # During warp the pitch stays at -.01. Project the sea tangent into
    # the crop so a line following the curved horizon cannot hide in the
    # horizontal grain measurement. Allow a few rows for pixel rounding.
    focal = 720 / .54
    x = np.arange(1280)
    u = (x - 639.5) / focal
    radius, height = 6371000, 3650
    dip = np.arccos(radius / (radius + height))
    horizon = 331.5 + focal * np.tan(np.arcsin(np.sin(dip) * np.sqrt(1 + u*u)) - .01)
    rows = np.rint(horizon).astype(int) + np.arange(-3, 4)[:, None]
    seam = []
    stats = []
    for i, frame in enumerate(frames):
        pitch = .005 * min(12, max(0, i - 24))
        y = 220 + round(np.tan(pitch) * 720 / .54)
        strip = frame[y:y+80, :, :3] @ luma
        stats.append((np.diff(strip, n=2, axis=1).std(), strip.std()))
        if i >= 36:
            band = frame[rows, x, :3] @ luma
            seam.append(np.abs(np.diff(band, axis=0)).mean(axis=1).max())
    print(path, 'horizon jump during warp', round(np.mean(seam), 2))
    assert np.mean(seam) < 9, 'Ocean horizon cuts through foreground clouds'
    for stage, first, end in [('cold', 0, 1), ('steady', 16, 24), ('pan', 25, 36), ('warp', 36, 48)]:
        noise, contrast = np.mean(stats[first:end], axis=0)
        print(path, stage, 'grain and contrast', round(noise, 2), round(contrast, 2))
        assert noise < 2.4, 'Speckled distant cloud banks'
        assert contrast > 14, 'Lost distant cloud structure'


def inspect_near(path):
    # The lower screen edge continually uncovers pixels without history.
    # Measure fine-scale grain there and track the same rays higher up.
    frames = np.memmap(path, np.uint8, 'r', shape=(64, 640, 1280, 4))
    luma = np.array([.21, .72, .07], dtype='f')
    u, v = np.meshgrid(np.arange(40, 1240, 3) - 639.5, np.arange(180, 600, 3) + 80.5)
    focal = 720 / .54
    c, s = np.cos(-.016), np.sin(-.016)
    z = c + v*s/focal
    coords = [(v*c - focal*s)/z - 80.5, u/z + 639.5]
    # Coherent horizontal bands survive averaging across the view.
    rows = (frames[14, 135:480, :, :3] @ luma).mean(axis=1)
    bands = (rows - gaussian_filter(rows, 10)).std()
    old = frames[16, :, :, :3] @ luma
    changes, grain, texture = [], [], []
    for rgb in frames[17:41, :, :, :3]:
        frame = rgb @ luma
        previous = map_coordinates(old, coords, order=1)
        changes.append((frame[180:600:3, 40:1240:3] - previous).std())
        strip = frame[-176:]
        smooth = gaussian_filter(strip, 4)
        grain.append((strip - smooth).std())
        texture.append((smooth - gaussian_filter(strip, 18)).std())
        old = frame
    print(path, 'motion error, grain, broad detail, bands',
          np.round([np.mean(changes), np.mean(grain), np.mean(texture), bands], 3))
    assert bands < .65, 'Horizontal shading bands in near view'
    assert np.mean(grain) < .85, 'Noisy newly exposed cloud'
    assert np.mean(changes) < .4, 'Lighting unstable during rotation'
    assert np.mean(texture) > 2, 'Lost cloud structure during rotation'


def inspect(path):
    wind = path.stem.startswith("wind")
    start = 112 if wind else 48
    frames = np.memmap(path, np.uint8, 'r', shape=(start + 48, 640, 1280, 4))
    luma = np.array([.21, .72, .07], dtype='f')
    still = frames[:start, :, :, :3].astype('f') @ luma
    flashes = np.count_nonzero(np.abs(np.diff(still, axis=0)) > 8) / (start - 1)
    stationary_edge = edge(still.mean(axis=0))
    del still

    # Project each ray into the previous view. The crop starts 480 rows
    # down the original 1440p frame, or 336 for the wind view.
    center = 383.5 if wind else 239.5
    u, v = np.meshgrid(np.arange(4, 1276) - 639.5, np.arange(4, 636) - center)
    focal = 720 / .54
    c, s = np.cos(.0008), np.sin(.0008)
    z = c + v * s / focal
    coords = [(v*c - focal*s)/z + center, u/z + 639.5]
    pan = frames[start:start+25, :, :, :3].astype('f') @ luma
    changes = 0
    for old, new in zip(pan, pan[1:]):
        previous = map_coordinates(old, coords, order=1)
        changes += np.count_nonzero(np.abs(new[4:-4, 4:-4] - previous) > 8)
    if wind:
        assert flashes < 150, 'Cloud edges flash as the weather moves'
        assert stationary_edge > 9, 'Blurred cloud edges in wind'
    if path.stem.startswith('limb'):
        assert flashes < 200, 'Flicker along the stationary ocean horizon'
        assert changes / 24 < 1200, 'Horizon unstable during tilt'
        assert edge(pan[-1]) > 8, 'Excessive blur during tilt'
    print(path, 'changes/frame still and tilt', round(flashes), round(changes / 24),
          'p99 edge still and end of tilt', round(stationary_edge, 2), round(edge(pan[-1]), 2))


if __name__ == '__main__':
    for capture in sys.argv[1:] or ['.build']:
        modes = ('sequence', 'limb', 'wind', 'near', 'grazing', 'edge')
        files = sorted(p for stem in modes for p in Path(capture).glob(stem + '*.rgba'))
        if not files:
            flags = ' or '.join('--' + mode for mode in modes)
            raise SystemExit(f'No sequence captures in {capture}. Run render.exe {flags} first.')
        for path in files:
            if path.stem.startswith("edge"):
                inspect_edge(path)
            elif path.stem.startswith("grazing"):
                inspect_grazing(path)
            elif path.stem.startswith("near"):
                inspect_near(path)
            else:
                inspect(path)
