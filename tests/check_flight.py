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
    moving = np.fromfile(folder / f'flight_{case}.rgba', np.uint8).reshape(36, 720, 1280, 4)
    still = np.fromfile(folder / f'flight_{case}_ref.rgba', np.uint8).reshape(len(REFS), 720, 1280, 4)
    return moving[..., :3] @ LUMA, still[..., :3] @ LUMA


def timings(log):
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


def ssim_luma(a, b):
    # Global-window structural similarity on 0..255 luma (sigma=1.5 Gaussian).
    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    ma, mb = gaussian_filter(a, 1.5), gaussian_filter(b, 1.5)
    va = np.maximum(0.0, gaussian_filter(a * a, 1.5) - ma * ma)
    vb = np.maximum(0.0, gaussian_filter(b * b, 1.5) - mb * mb)
    cab = gaussian_filter(a * b, 1.5) - ma * mb
    num = (2 * ma * mb + c1) * (2 * cab + c2)
    den = (ma * ma + mb * mb + c1) * (va + vb + c2)
    return float((num / np.maximum(den, 1e-6)).mean())


def metrics(moving, still):
    out = []
    for i, r in enumerate(REFS):
        a, b = moving[r], still[i]
        err = a - b
        # Split residual error into perceptual blotchiness (low/mid-freq) vs Nyquist speckle.
        blotch = gaussian_filter(err, 1.5)
        speck = err - blotch
        ga = np.hypot(*np.gradient(gaussian_filter(a, 1)))
        gb = np.hypot(*np.gradient(gaussian_filter(b, 1)))
        ga_c, gb_c = ga - ga.mean(), gb - gb.mean()
        denom = np.sqrt((ga_c * ga_c).sum() * (gb_c * gb_c).sum())
        edge_corr = float((ga_c * gb_c).sum() / max(denom, 1e-6))
        out.append((np.abs(err).mean(), np.percentile(np.abs(err), 99),
                    blotch.std(), speck.std(), edge_corr,
                    np.percentile(ga, 99) / max(np.percentile(gb, 99), 1e-3),
                    ssim_luma(a, b)))
    return np.array(out)


def main(folder, log=None):
    folder = Path(folder)
    times = timings(Path(log) if log else folder / 'flight.log')
    if log and any(len(times.get(case, [])) != 36 for case in CASES):
        raise ValueError(f'Incomplete flight timings in {log}')
    print('case        mae   p99  blotch speck  ecorr  edge   ssim   ms_mean strides')
    summary = {}
    for case in CASES:
        moving, still = load(folder, case)
        m = metrics(moving, still)
        t = times.get(case, [])
        ms = np.array([x[0] for x in t]) if t else np.zeros(1)
        strides = np.bincount([x[1] for x in t], minlength=5)[1:] if t else np.zeros(4, int)
        mae, p99, blotch, speck, ecorr, edge, ssim = m.mean(axis=0)
        summary[case] = dict(mae=mae, p99=p99, blotch=blotch, speck=speck, ecorr=ecorr,
                             edge=edge, ssim=ssim, ms=ms.mean(), p95=np.percentile(ms, 95))
        print(f'{case:10s} {mae:5.2f} {p99:5.1f}  {blotch:6.3f} {speck:5.3f}  {ecorr:5.3f}  {edge:4.2f}  {ssim:6.4f}  '
              f'{ms.mean():6.2f}  {"/".join(map(str, strides))}')
        assert still.std() > 8, f'{case}: settled reference has no cloud structure'
    return summary


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else '.build', sys.argv[2] if len(sys.argv) > 2 else None)
