"""Compare distributions across seasons and test out-of-order seeks on the GPU."""
import json
import time

import synoptic as syn
import spectrum
from synoptic import climate, wx, np
from fetch import DATES

AREA = wx.AREA.reshape(360, 2).mean(axis=1)
LAT = wx.LAT.reshape(360, 2).mean(axis=1)
LON = wx.LON.reshape(720, 2).mean(axis=1)


def mean(grid):
    return float(np.average(grid.mean(axis=1), weights=AREA))


def describe(grid):
    """Compare synthetic and observed fields at a common half-degree support."""
    avg = mean(grid)
    result = dict(cover=avg, clear=mean(grid < .1), overcast=mean(grid > .9))
    for degrees in (1, 5, 15):
        k = 2*degrees
        weights = AREA.reshape(-1, k).mean(axis=1)
        blocks = (grid*AREA[:, None]).reshape(360//k, k, 720//k, k).mean(axis=(1, 3))
        variance = ((blocks/weights[:, None]-avg)**2).mean(axis=1)
        result[f'contrast_{degrees}deg'] = float(np.sqrt(np.average(variance, weights=weights)))
    result['east_1deg'] = mean(abs(grid-np.roll(grid, 2, axis=1)))
    result['north_1deg'] = float(np.average(abs(grid[2:]-grid[:-2]).mean(axis=1), weights=AREA[1:-1]))
    return result


def average(rows):
    return {k: float(np.mean([row[k] for row in rows])) for k in rows[0]}


def sample_centres(field):
    """The shader visits half-degree cell centres, which are ERA5 nodes."""
    if field.shape != (721, 1440) or not np.isfinite(field).all():
        raise ValueError('Expected a finite 0.25 degree ERA5 field')
    return np.roll(field[1::2, 1::2], 360, axis=1)


def reference():
    scores, metrics, powers, flow = [], [], [], []
    for stamp in DATES:
        with np.load(wx.WORK/'input'/(stamp+'.npz'), allow_pickle=False) as data:
            cover, low, mid, high = [sample_centres(data[name])
                                     for name in ('reference', 'low', 'mid', 'high')]
        values, power = spectrum.tropics(cover, low, mid, high)
        metrics.append(values)
        flow.append(spectrum.flow(cover, low))
        powers.append(power)
        scores.append(describe(cover))
        if stamp == '2022-12-07T09':
            early = cover
        if stamp == '2022-12-07T15':
            late = cover
    return dict(count=len(scores), stats=average(scores), change_6h=mean(abs(early-late)),
                tropics=average(metrics)), np.mean(powers, axis=0), flow


def sites(grid):
    result = {}
    for site, (lat, lon) in wx.SITES.items():
        rows = abs(LAT-lat)<2
        region = grid[rows][:, abs(LON-lon)<2]
        result[site] = float(np.average(region.mean(axis=1), weights=AREA[rows]))
    return result


def percentiles(values):
    return dict(zip(('p50', 'p95', 'p99'), np.percentile(values, [50, 95, 99]).tolist()))


def seasonal_flow(flow):
    """Synthetic seasonal summaries. The sparse ERA5 snapshots cannot support a seasonal fit."""
    seasons = ('DJF', 'MAM', 'JJA', 'SON')
    result = {}
    for i, season in enumerate(seasons):
        rows = [row for month, row in enumerate(flow) if (month+1) % 12//3 == i]
        summary = {}
        for key in rows[0]:
            coherence, zonal, _ = zip(*(row[key] for row in rows))
            summary[key] = dict(coherence=float(np.mean(coherence)), zonal_bias=float(np.mean(zonal)))
        result[season] = summary
    return result


def ensemble(atlas):
    # Compare annual geography to the atlas separately from single-scene structure.
    # Each month samples the same number of different years.
    expected = np.repeat(np.repeat(atlas[0, ..., 0].mean(axis=0)/255, 3, axis=0), 3, axis=1)
    accum = np.zeros_like(expected)
    scores, gpu, cpu = [], [], []
    seam, metrics, powers, flow = [], [], [], []
    for year in range(0, 12, 3):
        frames = []
        for i in range(36):
            ut = syn.YEAR*(year+i//12+climate.CENTRES[i % 12]/366)
            start = time.perf_counter()
            frames.append(syn.systems(atlas, ut))
            cpu.append(1000*(time.perf_counter()-start))
        maps, ms = syn.generate(atlas, frames, profile=True)
        gpu.extend(ms[4:])
        for pair in maps:
            cover = syn.coverage(pair)
            layers = pair[0, ..., :3].transpose(2, 0, 1).astype('f')/255
            values, power = spectrum.tropics(cover, *layers)
            flow.append(spectrum.flow(cover, layers[0]))
            metrics.append(values)
            powers.append(power)
            accum += cover
            scores.append(describe(cover))
            diff = abs(cover-np.roll(cover, 1, axis=1))
            seam.append(float(np.average(diff[:, 0], weights=AREA)/mean(diff)))
    if len(gpu) < 64:
        raise RuntimeError('Insufficient valid timestamps')
    actual = accum/len(scores)
    with np.load(wx.WORK/'input/2017-09-08T12.npz', allow_pickle=False) as data:
        sample = sample_centres(data['reference'])
    generated, _ = syn.generate(atlas, [syn.systems(atlas, 250*syn.DAY)])
    wx.gallery(climate.WORK, None, [
        ('normal', 'Annual mean   /   ERA5 monthly atlas', expected),
        ('ensemble', 'Annual mean   /   144 synthetic fields', actual),
        ('example', 'Individual field   /   ERA5, September 8, 2017 at 12 UTC', sample),
        ('generated', 'Individual field   /   synthetic day 250, independent systems', syn.coverage(generated[0])),
    ])
    return dict(count=len(scores), stats=average(scores), target_cover=mean(expected),
                annual_mae=mean(abs(expected-actual)), sites=sites(actual), target_sites=sites(expected),
                seam_ratio=float(np.mean(seam)), gpu_ms=percentiles(gpu), python_ms=percentiles(cpu),
                tropics=average(metrics), seasonal_flow=seasonal_flow(flow)), np.mean(powers, axis=0), flow


def temporal(atlas):
    # Both seed windows, month and year wrap, and a distant reverse seek.
    edges = [0, -syn.SLOT, syn.WINDOW, syn.YEAR, syn.YEAR*climate.CENTRES[3]/366, 1000*syn.YEAR]
    frames = [syn.systems(atlas, t+dt) for t in edges for dt in (-1, 1)]
    start = 250*syn.DAY
    for dt in (0, 60, 3600, 21600, syn.YEAR, -431*syn.YEAR, 0):
        frames.append(syn.systems(atlas, start+dt))
    maps, _ = syn.generate(atlas, frames)
    tiled, timings = syn.generate(atlas, frames, strips=True)
    if len(timings) < 50:
        raise RuntimeError('Insufficient valid strip timestamps')
    fields = [syn.coverage(pair) for pair in maps]
    jumps = [mean(abs(a-b)) for a, b in zip(fields[:2*len(edges):2], fields[1:2*len(edges):2])]
    control, _ = syn.generate(atlas, [frames[-1]], software=True)
    diff = abs(control[0].astype('f')-maps[-1])/255
    return dict(max_boundary_change_2s=max(jumps), repeat_exact=bool(np.array_equal(maps[-7], maps[-1])),
                strips_exact=bool(np.array_equal(maps, tiled)), strip_ms=percentiles(timings[8:]),
                change_1min=mean(abs(fields[-7]-fields[-6])), change_1h=mean(abs(fields[-7]-fields[-5])),
                change_6h=mean(abs(fields[-7]-fields[-4])), change_1year=mean(abs(fields[-7]-fields[-3])),
                warp_mae=float(diff.mean()), warp_p99=float(np.percentile(diff, 99)))


if __name__ == '__main__':
    atlas = syn.read_atlas()
    era, reference_power, reference_flow = reference()
    generated, synthetic_power, generated_flow = ensemble(atlas)
    for entry, spectra in [(era, reference_power), (generated, synthetic_power)]:
        entry['spectrum_rms'] = {key: spectrum.bands(p) for key, p in zip(spectrum.LAYERS, spectra)}
    fft = spectrum.compare(climate.WORK/'spectrum.png', reference_power, synthetic_power)
    report = dict(era5=era, synthetic=generated, temporal=temporal(atlas), fft=fft,
                  flow=spectrum.compare_flow(reference_flow, generated_flow))
    content = json.dumps(report, indent=2)
    (climate.WORK/'calibration.json').write_text(content, encoding='utf8')
    print(content)
