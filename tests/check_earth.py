"""Check the Earth views written by tests/earth.cpp."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.fft import irfft2, rfft2
from scipy.ndimage import gaussian_filter, label


def check():
    orbit = Path('.build/earth-orbit.rgba').read_bytes()
    local = Path('.build/earth-local-orbit.rgba').read_bytes()
    scale = 3 if len(orbit) == 1920*1080*4 else 1
    if scale == 3 and orbit != local:
        raise AssertionError('Matched native-resolution orbit cameras disagree')
    # In the central crop the former 27.9 km billow and 68 km bank tiles span
    # about 23 and 57 pixels respectively at the smaller test resolution.
    red = np.frombuffer(orbit, np.uint8).reshape(360*scale, 640*scale, 4)[:, :, 0]
    crop = red[60*scale:-60*scale, 200*scale:-200*scale].astype(float)
    crop -= gaussian_filter(crop, 5*scale)
    for lo, hi in [(21, 26), (54, 61)]:
        peak = max(np.corrcoef(axis[:-lag].ravel(), axis[lag:].ravel())[0, 1]
                   for axis in (crop, crop.T) for lag in range(lo*scale, hi*scale+1))
        print(f'Earth orbit detail correlation at {lo*scale}-{hi*scale} px = {peak:.3f}')
        if not peak < .16:
            raise AssertionError('Possible repeated cloud tiles')


def check_repetition(scene, crop, sigma, lo, hi, limit):
    # A projected repeat can miss the horizontal or vertical axis by
    # several pixels. Search the whole annulus in a local tangent patch.
    crop = crop.astype(np.float32)
    high = crop-gaussian_filter(crop, sigma)
    h,w = high.shape
    power = abs(rfft2(high, s=(2*h, 2*w)))**2
    corr = irfft2(power)
    y,x = np.ogrid[-hi:hi+1, -hi:hi+1]
    r2 = x*x+y*y
    ring = np.where((r2>=lo*lo) & (r2<=hi*hi), corr[y,x], 0)
    i,j = np.unravel_index(ring.argmax(), ring.shape)
    peak = ring[i,j]/max(1, corr[0,0])
    print(f'{scene} peak correlation = {peak:.3f} at ({j-hi}, {i-hi}) px')
    if peak > limit or high.std() < 1:
        raise AssertionError(f'Check {scene} for repetition or missing detail')


def check_bench(rss=False):
    prefix = 'rss' if rss else 'earth'

    def red(scene):
        path = Path(f'.build/{prefix}-{scene}.rgba')
        return np.fromfile(path, np.uint8).reshape(2160, 3840, 4)[:, :, 0]

    if rss:
        # At this zoom the repeated 68 km cell spans about 16 pixels.
        check_repetition('RSS full disc', red('map')[650:1500, 1500:2350], 4, 10, 65, .10)
        if not np.array_equal(red('paused'), red('repeat')):
            raise AssertionError('Paused cloud image changed')
        check_grid(red)
        return

    crop = red('map')[450:1600, 1300:2400].astype(float)
    fine = np.std(crop-gaussian_filter(crop, 2))
    print(f'Orbital fine contrast = {fine:.2f} levels')
    if not 3 < fine < 14:
        raise AssertionError('Check for missing orbital detail or excess grain')
    # Zero padding avoids correlating opposite edges. Look for repeating
    # structures along both screen axes, excluding the central peak.
    high = crop-gaussian_filter(crop, 6)
    for axis in (high, high.T):
        spectrum = np.fft.rfft(axis, n=2*len(axis), axis=0)
        correlation = np.fft.irfft((abs(spectrum)**2).sum(axis=1))
        peak = correlation[15:260].max()/correlation[0]
        print(f'Orbital peak correlation at 15-259 px = {peak:.3f}')
        if peak > .12:
            raise AssertionError('Check orbital detail for repeating patterns')

    check_repetition('disk', red('disk')[650:1500,1500:2350], 6, 17, 300, .11)
    check_repetition('map', red('map')[400:1650,1250:2550], 12, 50, 420, .11)
    check_repetition('zoom', red('zoom')[200:1800,200:1550], 60, 140, 460, .10)

    # Matched sand background, fixed low sun. A shadow may only
    # attenuate the background. Require both clear and shaded areas.
    loss = red('shadow-off').astype(np.int16)-red('shadow-on')
    shaded = (loss >= 8).mean()
    print(f'Orbital shadow attenuation = {loss.max()} levels, shaded area {shaded:.1%}')
    if loss.min() < -1 or loss.max() > 42 or not .005 < shaded < .85:
        raise AssertionError('Check orbital shadow strength and compositing')

    # Count detached patches at fixed display resolution, paired with
    # bright area so that simply clearing the sky cannot pass.
    for scene, region, fraction, limit in (
        ('zoom', np.s_[:,1800:], .75, 400),
        ('map', np.s_[400:1650,1250:2550], .50, 1000),
    ):
        rgb = np.memmap(f'.build/earth-{scene}.rgba', dtype='u1', mode='r',
                        shape=(2160,3840,4))[region][:,:,:3]
        bright = rgb @ np.array([.299,.587,.114], dtype='f') >= 105.5
        ids,_ = label(bright, np.ones((3,3)))
        tiny = np.count_nonzero(np.bincount(ids.ravel())[1:] <= 16)
        print(f'{scene} detached patches up to 16 pixels = {tiny}, bright area {bright.mean():.1%}')
        if tiny > limit or abs(bright.mean()-fraction) > .05:
            raise AssertionError('Inspect cloud fragmentation and bright area')

    # Reverse the sun at fixed weather. Remove broad illumination so
    # that a surface tint alone cannot pass the directional relief test.
    def relief(scene):
        patch = red(scene)[300:1750,1750:2090].astype(float)
        return patch-gaussian_filter(patch, 12)
    difference = (relief('dawn')-relief('dusk')).std()
    print(f'Twilight directional difference = {difference:.2f} levels')
    if not 6 < difference < 38:
        raise AssertionError('Check for flat twilight or excessive relief')

    check_grid(red)


def check_grid(red):
    for scene in ('pad', 'deck', 'inside', 'breakout', 'overcast', 'ascent'):
        crop = red(scene)[144:2016, 144:3696].astype(float)
        high = crop-gaussian_filter(crop, 3)
        for period in (4, 6):
            cells = high.reshape(len(high)//period, period, high.shape[1]//period, period)
            bias = np.ptp(cells.mean(axis=(0, 2)))
            print(f'{scene} phase bias at {period} px = {bias:.3f} levels')
            if bias > .5:
                raise AssertionError('Check temporal reconstruction for a visible grid')


if __name__ == '__main__':
    if '--bench' in sys.argv or '--rss-bench' in sys.argv:
        check_bench('--rss-bench' in sys.argv)
    else:
        check()
