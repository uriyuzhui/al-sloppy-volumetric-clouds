"""Compare moving flight frames from `render.exe --flight` with settled references.

Each case settles, then moves like a KSP chase camera (orbit, climb, dolly).
Selected poses are also rendered held still from a cold start. The moving
frame should stay close to that settled image: differences at a coarse scale
indicate lag or ghosting, differences at a fine scale indicate grain or blur.
"""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import gaussian_filter

CASES = ('orbit15', 'orbit30', 'orbit60', 'orbit120', 'ascent', 'combo', 'dolly')
REFS = (3, 11, 19, 27, 35)
LUMA = np.array([.21, .72, .07], dtype='f')


def load(folder, case):
    moving = np.fromfile(folder / f'flight_{case}.rgba', np.uint8).reshape(-1, 720, 1280, 4)
    still = np.fromfile(folder / f'flight_{case}_ref.rgba', np.uint8).reshape(-1, 720, 1280, 4)
    return moving[..., :3] @ LUMA, still[..., :3] @ LUMA


def timings(folder):
    log = folder / 'flight.log'
    rows = {}
    if not log.exists():
        return rows
    raw = log.read_bytes()
    text = raw.decode('utf-16') if raw[:2] in (b'\xff\xfe', b'\xfe\xff') else raw.decode('utf-8', 'replace')
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[0] in CASES:
            rows.setdefault(parts[0], []).append((float(parts[2]), int(parts[3])))
    return rows


def metrics(moving, still):
    out = []
    for i, r in enumerate(REFS):
        a, b = moving[r], still[i]
        la, lb = gaussian_filter(a, 3), gaussian_filter(b, 3)
        ha, hb = a - gaussian_filter(a, 1.5), b - gaussian_filter(b, 1.5)
        ea = np.percentile(np.hypot(*np.gradient(gaussian_filter(a, 1))), 99)
        eb = np.percentile(np.hypot(*np.gradient(gaussian_filter(b, 1))), 99)
        out.append((np.abs(a - b).mean(), np.percentile(np.abs(a - b), 99),
                    np.abs(la - lb).mean(), ha.std() / max(hb.std(), 1e-3), ea / max(eb, 1e-3)))
    return np.array(out)


def main(folder):
    folder = Path(folder)
    times = timings(folder)
    print('case        mae   p99   coarse  fine  edge   ms_mean ms_p95  strides')
    summary = {}
    for case in CASES:
        moving, still = load(folder, case)
        m = metrics(moving, still)
        t = times.get(case, [])
        ms = np.array([x[0] for x in t]) if t else np.zeros(1)
        strides = np.bincount([x[1] for x in t], minlength=5)[1:] if t else np.zeros(4, int)
        mae, p99, coarse, fine, edge = m.mean(axis=0)
        summary[case] = dict(mae=mae, p99=p99, coarse=coarse, fine=fine, edge=edge,
                             ms=ms.mean(), p95=np.percentile(ms, 95))
        print(f'{case:10s} {mae:5.2f} {p99:5.1f}  {coarse:5.2f}  {fine:4.2f}  {edge:4.2f}  '
              f'{ms.mean():6.2f} {np.percentile(ms, 95):6.2f}   {"/".join(map(str, strides))}')
        assert still.std() > 8, f'{case}: settled reference has no cloud structure'
    return summary


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else '.build')
