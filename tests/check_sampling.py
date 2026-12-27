"""Compare render.exe --sampling sequences or replay_atlas.exe cumulus views."""
from pathlib import Path
import argparse
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import gaussian_filter, label, map_coordinates, maximum_filter


def frames(folder, scene, mode):
    path = folder / f'sample_{scene}_{mode}.rgba'
    return np.memmap(path, dtype='u1', mode='r').reshape(17, 720, 1280, 4)


def luma(frame):
    return frame[:, :, :3] @ np.array([.21, .72, .07], dtype='f')


def measure(img, ref):
    # Preserve low-frequency exposure differences separately. Pool residuals
    # horizontally before measuring vertical changes to isolate long stripes.
    err = img - ref
    rows = err.reshape(720, 10, 128).mean(2)
    band = np.abs(rows[4:] - rows[:-4])
    # Coherent gradients after light smoothing, excluding strong reference edges.
    smooth = gaussian_filter(err, 2)
    gradient = np.hypot(*np.gradient(smooth))
    edges = np.hypot(*np.gradient(ref))
    mask = edges < 2
    return (np.abs(err).mean(), err.mean(), np.percentile(band, 99),
            np.percentile(gradient[mask], 95), np.hypot(*np.gradient(img)).mean())


def previous_pixels(scene, tick):
    """Reproject a central crop for the fixed-eye paths in runConsistency."""
    def scale(k):
        return (.42 if scene == 'fov_high' else .65) - .09 * min(1, k/6, (16-k)/6)

    # Both screen axes have a 1440/1.08 focal length at unit lens scale.
    y, x = np.ogrid[:720, :1280]
    factor = scale(tick) * (1.08 / 1440)
    u, v = (x-639.5)*factor, (359.5-y)*factor
    angle = .01 if scene == 'rotate_pitch' else 0
    c, s = np.cos(angle), np.sin(angle)
    focal = (1440 / 1.08) / scale(tick-1) / (c-v*s)
    return np.broadcast_arrays(359.5-(s+v*c)*focal, 639.5+u*focal)


def cumulus_rows(folder, field=False):
    # These crops are tied to the 960x540 Kerbin cameras in replay_atlas.
    # Pool narrow columns, then measure vertical reversals over six rows.
    # A smooth ramp contributes zero, even across a strong silhouette.
    from PIL import Image
    if field:
        views = ('road', 'elevated', 'over', 'north', 'south')
        crop, width = np.s_[205:280, 60:300], 10
    else:
        views = ('sparse', 'scattered', 'mixed', 'mixed-flight')
        crop, width = np.s_[235:330, 222:738], 12
    for name in views:
        data = np.fromfile(folder / (name + '.rgba'), dtype='u1').reshape(540, 960, 4)
        Image.fromarray(data[:, :, :3]).save(folder / (name + '.png'))
        if name == views[0]:
            red = data[crop][:, :, 0]
            rows = red.reshape(len(red), -1, width).mean(2)
            left = rows[3:-3] - rows[:-6]
            right = rows[6:] - rows[3:-3]
            reversal = (abs(left) + abs(right) - abs(left + right)) * .5
            # Report occupied area too. A missing cloud would score perfectly.
            print(folder, 'p95 %.2f p99 %.2f footprint %.1f%%' %
                  (*np.percentile(reversal, [95, 99]), 100 * (red > 120).mean()))


def street_axis(mask):
    """Row direction (degrees north of east) and concentration at 3–9 km."""
    h, w = mask.shape
    window = np.outer(np.hanning(h), np.hanning(w))
    power = abs(np.fft.fft2(window * (mask - mask.mean())))**2
    east = np.fft.fftfreq(w, d=36/h)[None, :]
    north = -np.fft.fftfreq(h, d=36/h)[:, None]
    freq = np.hypot(east, north)
    power *= (freq >= 1/9) & (freq <= 1/3)
    # Spectral peaks are perpendicular to the rows. Double angles to
    # combine opposite directions without requiring a particular wind sign.
    moment = -(power * np.exp(2j*np.arctan2(north, east))).sum() / max(1e-12, power.sum())
    return np.angle(moment, deg=True)/2, abs(moment)


def aligned_streets(axis, strength, expected_deg):
    """Common tolerance for the fixed-footprint climb and drift cameras."""
    error = abs((axis - expected_deg + 90) % 180 - 90)
    return error <= 12 and strength >= .45


def clear_centres(mask):
    """Return enclosed clear interiors in km² in the fixed 36 km climb."""
    scale = len(mask) / 36
    # Smooth out the smallest puffs. Bridge rim breaks of up to 1 km
    # before measuring the remaining clear core. Exclude cropped cells.
    rims = gaussian_filter(mask.astype('f'), .15 * scale) > .38
    water = ~maximum_filter(rims, size=2 * round(.50 * scale) + 1)
    centres, _ = label(water)
    area = np.bincount(centres.ravel()) / scale**2
    area[0] = 0
    area[centres[[0, -1], :]] = 0
    area[centres[:, [0, -1]]] = 0
    return area[area > 4]


def cumulus_climb(folder, street_deg=None, open_cells=False, closed_deck=None):
    """Track apparent cloud area and overlap across the fixed-footprint climb."""
    from PIL import Image
    print(folder, 'altitude_m bright_pct overlap_with_40km_pct',
          'row_deg concentration' if street_deg is not None else
          'centres clear_km2' if open_cells else
          'connected_pct p90_minus_p10 correlation' if closed_deck else '')
    failed = []
    baseline = np.memmap(folder / 'climb-40000.rgba', dtype='u1', mode='r')
    reference = baseline.reshape(540, 960, 4)[:, :, 0]
    baseline = reference > 120
    for altitude in (30000, 40000, 47500, 55000, 62500, 70000, 90000):
        path = folder / f'climb-{altitude}.rgba'
        data = np.fromfile(path, dtype='u1').reshape(540, 960, 4)
        Image.fromarray(data[:, :, :3]).save(path.with_suffix('.png'))
        # Daylit clouds against the dark ocean in these two camera paths.
        # Changing the sun, surface or exposure requires a different mask.
        mask = data[:, :, 0] > 120
        union = (mask | baseline).sum()
        overlap = 100 * (mask & baseline).sum() / union if union else np.nan
        stats = ''
        if street_deg is not None:
            axis, strength = street_axis(mask)
            stats = f'{axis:.2f} {strength:.2f}'
            if not aligned_streets(axis, strength, street_deg):
                failed.append(altitude)
        if open_cells:
            areas = clear_centres(mask)
            stats = f'{len(areas)} {areas.sum():.1f}'
            # For this isolated column only. Reject nearly solid sheets,
            # isolated wisps and the loss of features at the orbital blend.
            if not (.10 < mask.mean() < .60 and overlap >= 60 and
                    len(areas) >= 2 and areas.sum() >= 35):
                failed.append(altitude)
        if closed_deck:
            # Almost identical binary masks can still hide a complete
            # change of pattern. Track the shading in the same footprint.
            components, _ = label(mask)
            largest = np.bincount(components.ravel())[1:].max(initial=0) / mask.size
            red = data[:, :, 0]
            spread = np.ptp(np.percentile(red, [10, 90]))
            corr = (np.corrcoef(reference.ravel(), red.ravel())[0, 1]
                    if spread and np.ptp(reference) else 0)
            stats = f'{100 * largest:.2f} {spread:.1f} {corr:.3f}'
            # A thinner margin must retain appreciable openings.
            bounds = (.96, 1) if closed_deck == 'closed' else (.80, .97)
            if not (bounds[0] <= largest and mask.mean() <= bounds[1] and
                    spread >= 20 and corr >= .50):
                failed.append(altitude)
        print(altitude, '%.2f %.2f' % (100 * mask.mean(), overlap), stats)
    if failed and closed_deck:
        raise SystemExit(f'Unexpected {closed_deck} extent or shading at {failed} m')
    if failed and open_cells:
        raise SystemExit(f'Missing open cells or poor flight/orbit overlap at {failed} m')
    if failed:
        raise SystemExit(f'Weak or misaligned streets (expected {street_deg:g} degrees) at {failed} m')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('captures', type=Path, nargs='?', default=Path('.build'))
    ap.add_argument('--reference', type=Path, help='baseline capture directory')
    cu = ap.add_mutually_exclusive_group()
    cu.add_argument('--cu-replay', action='store_true',
                    help='save 960x540 replay PNGs and measure stripes under the sparse cloud')
    cu.add_argument('--cu-field', action='store_true',
                    help='save 960x540 field PNGs and measure stripes in the road view')
    cu.add_argument('--cu-climb', action='store_true',
                    help='save 960x540 ascent PNGs and compare with the 40 km view')
    shape = ap.add_mutually_exclusive_group()
    shape.add_argument('--street-deg', type=float,
                       help='check isolated --cu-climb rows against this angle north of east')
    shape.add_argument('--open-cells', action='store_true',
                       help='check clear centres in the isolated open --cu-climb fixture')
    shape.add_argument('--closed-deck', choices=('closed', 'closed-margin'),
                       help='check connected area and relief for this --cu-climb fixture')
    args = ap.parse_args()
    if args.closed_deck and not args.cu_climb:
        ap.error('--closed-deck requires --cu-climb')
    if args.open_cells and not args.cu_climb:
        ap.error('--open-cells requires --cu-climb')
    if args.street_deg is not None and (not args.cu_climb or not np.isfinite(args.street_deg)):
        ap.error('--street-deg requires --cu-climb and a finite angle')
    if args.cu_climb:
        if args.reference:
            cumulus_climb(args.reference)
        cumulus_climb(args.captures, args.street_deg, args.open_cells, args.closed_deck)
        return
    if args.cu_replay or args.cu_field:
        if args.reference:
            cumulus_rows(args.reference, args.cu_field)
        cumulus_rows(args.captures, args.cu_field)
        return
    print('scene mode frame mae bias band99 contour95 edge temporal99')
    for scene in ('zoom_mid', 'fov_high', 'rotate_pitch'):
        truth = frames(args.reference or args.captures, scene, 'ref')
        modes = {m: frames(args.captures, scene, m) for m in ('raw', 'full', 'sparse')}
        previous = {}
        for tick, frame in enumerate(truth):
            ref = luma(frame)
            if tick:
                coords = previous_pixels(scene, tick)
            for mode, capture in modes.items():
                img = luma(capture[tick])
                err = img - ref
                temporal = np.nan
                if tick:
                    old = map_coordinates(previous[mode], coords, order=1, cval=np.nan)
                    temporal = np.nanpercentile(np.abs(err-old), 99)
                previous[mode] = err
                values = (*measure(img, ref), temporal)
                print(scene, mode, tick, *(f'{v:.4f}' for v in values))


if __name__ == '__main__':
    main()
