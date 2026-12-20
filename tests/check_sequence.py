"""Inspect the RSS horizon crops from render.exe --sequence or --limb or --wind."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import gaussian_filter, map_coordinates


def edge(frame):
    return np.percentile(np.hypot(*np.gradient(gaussian_filter(frame, 1))), 99)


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
        files = sorted(p for stem in ('sequence', 'limb', 'wind') for p in Path(capture).glob(stem + '*.rgba'))
        if not files:
            raise SystemExit(f'No sequence captures in {capture}. Run render.exe --sequence or --limb or --wind first.')
        for path in files:
            inspect(path)
