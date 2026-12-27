"""Inspect the RSS flight sequences captured by tests/render.cpp."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import gaussian_filter, map_coordinates


def edge(frame):
    return np.percentile(np.hypot(*np.gradient(gaussian_filter(frame, 1))), 99)


def inspect_handoff(path):
    frames = np.memmap(path, np.uint8, 'r').reshape(46, 1440, 1280, 4)
    for name, start, stop, limit in [('limb', 125, 245, 100), ('lower', 780, 1330, 10)]:
        band = frames[:, start:stop, :, 0].astype('i2')
        delta = np.abs(np.diff(band, axis=0))
        flashes = np.count_nonzero(delta > 8) / len(delta)
        print(path, name, 'flashes/frame and peak', round(flashes, 1), delta.max())
        assert band.std() > 2, 'Lost cloud contrast in handoff'
        assert flashes < limit and delta.max() < 40, 'Unstable handoff at low blend weight'


def inspect_high(path):
    frames = np.memmap(path, np.uint8, 'r').reshape(-1, 640, 1280, 4)
    if path.stem.startswith('highlimb'):
        assert len(frames) == 36
        band = frames[:, 130:340, :, 0].astype('f')
        flashes = np.count_nonzero(np.abs(np.diff(band, axis=0)) > 8) / 35
        print(path, 'high limb flashes/frame', round(flashes, 1))
        assert band.std() > 12 and flashes < 100
    else:
        assert len(frames) == 25
        red = frames[1:, :, :, 0].astype('f')
        grain = np.diff(red, n=2, axis=2).std(axis=(1, 2))
        print(path, 'low sun zoom grain', round(grain.mean(), 2), round(grain.max(), 2))
        assert red.std() > 32 and grain.mean() < 2.9 and grain.max() < 3.05


def inspect_transition(path):
    frames = np.memmap(path, np.uint8, 'r', shape=(38, 640, 1280, 4))
    # Include the ice veil above the sea tangent, not just opaque banks.
    band = frames[:30, 180:225, :, 0].astype('f')
    flashes = np.count_nonzero(np.abs(np.diff(band, axis=0)) > 8) / 29
    print(path, 'transition flashes/frame and contrast', round(flashes, 1), round(band.std(), 1))
    assert band.std() > 25, 'Lost distant clouds in the orbital blend'
    assert flashes < 100, 'Flickering cloud fringe above the limb'


def inspect_climb(path):
    frames = np.memmap(path, np.uint8, 'r', shape=(25, 640, 1280, 4))
    red = frames[:, :, :, 0].astype('f')
    # Every move exceeds the history cut. Compare the worst moving
    # frame, since a good settled view can conceal an undersampled bank.
    grain = np.diff(red[1:], n=2, axis=2).std(axis=(1, 2)).max()
    contrast = red[1:].std(axis=(1, 2)).min()
    print(path, 'peak zoom grain and minimum contrast', round(grain, 2), round(contrast, 1))
    assert np.percentile(np.abs(red[12] - red[0]), 95) > 100, 'Camera did not cross the bank'
    assert contrast > 50, 'Lost structure during long zoom'
    assert grain < 2.5, 'Speckling during long zoom'


def inspect_zoom(path):
    frames = np.memmap(path, np.uint8, 'r', shape=(21, 640, 1280, 4))
    red = frames[:, :, :, 0].astype('f')
    # The first and last views coincide. Make sure the bank actually
    # moved during the intervening frames before comparing the return.
    travel = np.percentile(np.abs(red[10] - red[0]), 95)
    error = np.percentile(np.abs(red[-1] - red[0]), 99)
    # The old phase gradient produced a periodic comb near 18 screen
    # pixels at stride 3. Compare its power with adjoining frequencies.
    power = np.abs(np.fft.rfft(np.diff(red, n=2, axis=2), axis=2))**2
    spectrum = power.mean(axis=(0, 1))
    side = .5*(spectrum[58:64].mean() + spectrum[80:86].mean())
    ratio = spectrum[67:75].mean() / max(side, 1e-6)
    print(path, 'zoom travel, p99 return error and stripe power', travel, error, round(ratio, 2))
    assert travel > 20, 'Zoom failed to move the bank'
    assert error < 9, 'Stale cloud shape after zoom'
    assert ratio < 1.25, 'Periodic stripes during zoom'


def inspect_shadow(path):
    frames = np.memmap(path, np.uint8, 'r', shape=(18, 640, 1280, 4))
    # The central water strip is below the horizon and contains both
    # lit water and deep shadows. No cloud hits to supply history here.
    water = frames[:, 80:280, 80:1180, 2].astype('f')
    jump = np.percentile(np.abs(np.diff(water, axis=0)), 99.9)
    contrast = np.ptp(np.percentile(water[0], [5, 95]))
    print(path, 'shadow contrast and p99.9 frame change', contrast, jump)
    assert contrast > 35, 'Missing cloud shadows'
    assert jump <= 1, 'Shadow changes with sparse update phase'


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
    args = sys.argv[1:]
    steps_filter = None
    require_all = False
    captures = []
    i = 0
    while i < len(args):
        if args[i] == '--require-all':
            require_all = True
            i += 1
        elif args[i] == '--steps' and i + 1 < len(args):
            steps_filter = {s.strip() for s in args[i + 1].split(',') if s.strip()}
            i += 2
        else:
            captures.append(args[i])
            i += 1
    for capture in captures or ['.build']:
        modes = ('sequence', 'limb', 'wind', 'near', 'grazing', 'edge', 'shadow', 'zoom',
                 'transition', 'climb', 'highlimb', 'highzoom', 'handoff')
        if require_all:
            # Match the --all-seq budget exclusions in tests/render.cpp.
            if not steps_filter:
                raise SystemExit('--require-all needs --steps')
            files = sorted(Path(capture) / f'{mode}{step}.rgba'
                           for mode in modes for step in steps_filter
                           if (mode != 'near' or step == '32') and
                           (step != '96' or mode in ('sequence', 'limb', 'shadow')))
            missing = [p.name for p in files if not p.is_file()]
            if missing:
                raise SystemExit('Missing sequence captures: ' + ', '.join(missing))
        else:
            files = sorted(p for stem in modes for p in Path(capture).glob(stem + '*.rgba')
                           if p.stem[len(stem):].isdigit() and
                           (steps_filter is None or p.stem[len(stem):] in steps_filter))
        if not files:
            flags = ' or '.join('--' + mode for mode in modes)
            raise SystemExit(f'No sequence captures in {capture}. Run render.exe {flags} first.')
        for path in files:
            if path.stem.startswith("handoff"):
                inspect_handoff(path)
            elif path.stem.startswith("high"):
                inspect_high(path)
            elif path.stem.startswith("transition"):
                inspect_transition(path)
            elif path.stem.startswith("climb"):
                inspect_climb(path)
            elif path.stem.startswith("zoom"):
                inspect_zoom(path)
            elif path.stem.startswith("shadow"):
                inspect_shadow(path)
            elif path.stem.startswith("edge"):
                inspect_edge(path)
            elif path.stem.startswith("grazing"):
                inspect_grazing(path)
            elif path.stem.startswith("near"):
                inspect_near(path)
            else:
                inspect(path)
