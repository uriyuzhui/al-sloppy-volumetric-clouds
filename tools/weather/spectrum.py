"""Spatial diagnostics for half-degree cloud fraction, averaged over matched latitudes."""
import numpy as np
from scipy.fft import fft2, ifft2
from scipy.ndimage import gaussian_filter, map_coordinates

# Each patch spans 24 degrees. Frequencies are cycles per degree, not per km.
LAYERS = ('total', 'low', 'mid', 'high')
SIZE = 48
TAPER = np.outer(np.hanning(SIZE), np.hanning(SIZE)).astype('f')
FREQ = np.fft.fftfreq(SIZE, .5)
RADIUS = np.hypot(FREQ[:, None], FREQ)
BANDS = [(1, 2), (2, 4), (4, 8), (8, 24)]
SHIFT = np.minimum(np.arange(SIZE), SIZE-np.arange(SIZE))*.5
LAGS = np.hypot(SHIFT[:, None], SHIFT)
OFF_CENTRE = (LAGS >= 3.5) & (LAGS <= 11)


def patches(grid):
    """Three overlapping belts centred at 12 S, the equator and 12 N."""
    if grid.shape != (360, 720):
        raise ValueError('Expected half-degree cloud cover')
    rows = np.stack([grid[y:y+SIZE] for y in (132, 156, 180)])
    return rows.reshape(3, SIZE, 15, SIZE).transpose(0, 2, 1, 3).reshape(-1, SIZE, SIZE)


def power(grid):
    """Return the windowed 2D spectrum and a local repetition diagnostic."""
    grid = grid.astype('f', copy=False)
    windows = patches(grid)
    dc = (windows*TAPER).sum(axis=(1, 2), keepdims=True)/TAPER.sum()
    power = abs(fft2((windows-dc)*TAPER))**2/(SIZE**2*(TAPER**2).sum())
    # Remove the slow weather gradient before testing for repeated motifs.
    # Use circular lags so all displacements have equal sample counts.
    detail = patches(grid-gaussian_filter(grid, 2, mode=('nearest', 'wrap')))
    correlations = ifft2(abs(fft2(detail))**2).real
    active = correlations[:, 0, 0] > 1e-4
    peaks = correlations[active][:, OFF_CENTRE].max(axis=1)/correlations[active, 0, 0]
    return power.mean(axis=0), float(np.percentile(peaks, 90)) if peaks.size else 0.


def bands(spectrum):
    return {f'{a}_{b}deg': float(np.sqrt(spectrum[(RADIUS >= 1/b) & (RADIUS < 1/a)].sum()))
            for a, b in BANDS}


def orientation(grid, north):
    """Directional coherence and spatial correlation in one 20–50° belt."""
    if grid.shape != (360, 720):
        raise ValueError('Expected half-degree cloud cover')
    start = 80 if north else 220
    height, pad, lag = 60, 28, 20
    field = grid[start-pad:start+height+pad].astype('f', copy=False)

    def blur(a, scale):
        return gaussian_filter(a, scale, mode=('nearest', 'wrap'))

    # The squared complex gradient identifies opposite edges as parallel.
    # Its real and imaginary parts encode the two independent components
    # of the traceless local structure tensor.
    smoothed = blur(field, 1.5)
    dy = np.gradient(smoothed, axis=0)
    dx = .5*(np.roll(smoothed, -1, axis=1)-np.roll(smoothed, 1, axis=1))
    axis = (dx+1j*dy)**2
    energy = dx*dx+dy*dy
    region = slice(pad, -pad)
    local = blur(axis, 5)[region]
    weight = max(float(blur(energy, 5)[region].sum()), 1e-12)
    coherence = float(abs(local).sum()/weight)
    zonal = float(-local.real.sum()/weight)

    # Normalize at 1° scale, limiting the influence of near-clear areas.
    # Subtract the prevailing direction before comparing distant features.
    edges = (blur(axis, 2)/(blur(energy, 2)+.0004))[region]
    edges -= edges.mean()
    # Zero padding prevents correlation across the latitude boundaries.
    # Longitude wraps. Correct for fewer sample pairs at larger north/south lags.
    power = abs(fft2(edges, s=(2*height, grid.shape[1])))**2
    offsets = np.arange(-lag, lag+1)
    ac = ifft2(power).real[np.ix_(offsets, offsets)]
    ac *= height/(height-abs(offsets[:, None]))
    ac /= max(float(ac[lag, lag]), 1e-12)
    return coherence, zonal, ac


def flow(total, low):
    return {belt+'_'+layer: orientation(field, belt == 'north')
            for belt in ('south', 'north')
            for layer, field in [('total', total), ('low', low)]}


def compare_flow(reference, synthetic):
    """Compare mean orientation maps at every half-degree lag through ±10°."""
    def summary(samples, key):
        coherence, zonal, ac = zip(*(sample[key] for sample in samples))
        matrix = np.mean(ac, axis=0)
        centre = len(matrix)//2
        stats = dict(coherence=float(np.mean(coherence)), zonal_bias=float(np.mean(zonal)),
                     east_4deg=float(matrix[centre, centre+8]),
                     east_8deg=float(matrix[centre, centre+16]))
        return stats, matrix

    result = {}
    for key in reference[0]:
        obs, a = summary(reference, key)
        model, b = summary(synthetic, key)
        result[key] = dict(era5=obs, synthetic=model, rmse=float(np.sqrt(np.mean((a-b)**2))))
    return result


def sixfold_db(power):
    """Amplitude of a fixed six-spoke pattern, in dB, at 3–8 degree wavelengths."""
    # Interpolate log power on circular rings to avoid overweighting the axes
    # on a sparse Cartesian grid. Keep orientation until after averaging maps.
    theta = np.arange(144)*np.pi/72
    span = power.shape[0]*.5
    radii = np.arange(np.ceil(span/8), np.floor(span/3)+1)[:, None]
    rings = map_coordinates(np.log10(np.maximum(power, 1e-15)),
                            [radii*np.sin(theta), radii*np.cos(theta)],
                            order=1, mode='grid-wrap')
    return float(np.max(20*abs(np.mean(rings*np.exp(6j*theta), axis=1))))


def similarity(reference, synthetic):
    """Band-balanced Whittle contrast on mean spectra, with equal layer weights."""
    shape = (len(LAYERS), SIZE, SIZE)
    for p in (reference, synthetic):
        if p.shape != shape or not np.isfinite(p).all() or (p < 0).any():
            raise ValueError('Expected finite nonnegative spectra for all cloud layers')
    layers = {}
    for name, obs, model in zip(LAYERS, reference, synthetic):
        # Excess negative log likelihood relative to fitting each mean bin
        # exactly. Both halves of the real FFT get the same weight.
        delta = np.log(np.maximum(obs.astype(float), 1e-15))-np.log(np.maximum(model.astype(float), 1e-15))
        loss = np.expm1(delta)-delta
        by_band = {f'{a}_{b}deg': float(loss[(RADIUS >= 1/b) & (RADIUS < 1/a)].mean())
                   for a, b in BANDS}
        contrast = float(np.mean(list(by_band.values())))
        mae = abs(delta[(RADIUS > 0) & (RADIUS < 1)]).mean()*10/np.log(10)
        layers[name] = dict(loss=contrast, band_loss=by_band, similarity=float(np.exp(-contrast)),
                            mae_db=float(mae), reference_sixfold_db=sixfold_db(obs),
                            synthetic_sixfold_db=sixfold_db(model))
    overall = float(np.mean([v['loss'] for v in layers.values()]))
    return dict(loss=overall, similarity=float(np.exp(-overall)), layers=layers)


def tropics(total, low, mid, high):
    """Layer diagnostics from 20 S to 20 N. Runs wrap at the antimeridian."""
    area = np.cos(np.radians(np.arange(19.75, -20, -.5)))

    def mean(grid):
        return float(np.average(grid.mean(axis=1), weights=area))

    def run(grid):
        dense = grid > .7
        starts = dense & ~np.roll(dense, 1, axis=1)
        count = starts.sum(axis=1)+(dense.all(axis=1))
        length = np.dot(area, dense.sum(axis=1))*.5
        return float(length/np.dot(area, count)) if count.any() else 0.

    t, l, m, h = (x[140:220] for x in (total, low, mid, high))
    metrics = dict(run_deg=run(t), high_run_deg=run(h), low=mean(l), mid=mean(m), high=mean(h),
                   high_without_mid=mean((h>.5) & (m<.2)), all_three=mean((h>.5) & (m>.5) & (l>.5)))
    spectra = []
    for key, field in zip(LAYERS, (total, low, mid, high)):
        p, peak = power(field)
        metrics[key+'_repeat_p90'] = peak
        # A rotated pattern could cancel in the ensemble. Measure each date too.
        metrics[key+'_sixfold_db'] = sixfold_db(p)
        spectra.append(p)
    return metrics, np.array(spectra)


def compare(path, reference, synthetic):
    """All panels use a common logarithmic power scale. DC is masked."""
    from PIL import Image, ImageDraw, ImageFont
    scores = similarity(reference, synthetic)
    canvas = Image.new('RGB', (1080, 730), '#101923')
    draw = ImageDraw.Draw(canvas)
    title, text = ImageFont.load_default(24), ImageFont.load_default(17)
    draw.text((20, 12), 'Tropical cloud cover   /   2D Fourier power', fill='white', font=title)
    draw.text((793, 12), f"Mean similarity   {scores['similarity']:.3f}", fill='#8ee4cf', font=title)
    draw.text((20, 50), 'Spatial frequency increases from centre to edge. Brighter means more power.',
              fill='#9ed9ed', font=text)
    for row, (label, series) in enumerate([('ERA5', reference), ('ASVC', synthetic)]):
        for i, (layer, data) in enumerate(zip(LAYERS, series)):
            x, y = 20+264*i, 91+280*row
            draw.text((x, y), label+'   /   '+layer, fill='#e9f4fb', font=text)
            levels = np.clip((np.log10(np.maximum(data, 1e-8))+7)/5, 0, 1)
            levels[0, 0] = 0
            pixels = np.rint(255*np.fft.fftshift(levels)).astype('u1')
            tile = Image.fromarray(pixels).resize((240, 240), Image.Resampling.NEAREST)
            canvas.paste(tile, (x, y+26))
    for i, entry in enumerate(scores['layers'].values()):
        draw.text((20+264*i, 658), f"Similarity   {entry['similarity']:.3f}", fill='#8ee4cf', font=text)
    low = scores['layers']['low']
    draw.text((20, 692), f"Low cloud   /   Peak sixfold amplitude in the mean spectrum     "
              f"ERA5   {low['reference_sixfold_db']:.2f} dB      ASVC   {low['synthetic_sixfold_db']:.2f} dB",
              fill='#9ed9ed', font=text)
    canvas.save(path)
    return scores
