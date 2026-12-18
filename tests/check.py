"""Inspect RGBA readbacks from tests/render.cpp, with Pillow and NumPy."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from PIL import Image, ImageChops, ImageFilter, ImageStat


def grain(image):
    return np.abs(np.diff(image[240:, 240:760], n=2, axis=1)).mean()


def edge_strength(image):
    # Measure the same storm wall at the scale of its resolved folds.
    wall = Image.fromarray(image[240:, 240:760].astype('uint8'))
    smooth = np.asarray(wall.filter(ImageFilter.GaussianBlur(2)), dtype=float)
    return np.quantile(np.hypot(*np.gradient(smooth)), .99)


# Compare bank locations, allowing for unresolved subpixel cloud edges.
def bank_average(values):
    return values.reshape(54, 10, 96, 10).mean(axis=(1, 3))


def deck_detail(scene):
    # Difference of Gaussians isolates small billows without measuring
    # pixel noise or counting broad changes in sunlight as fine texture.
    def blur(patch, radius):
        return np.asarray(patch.filter(ImageFilter.GaussianBlur(radius)), float)

    core = scene.crop((450, 810, 865, 1070))
    rim = scene.crop((370, 625, 1010, 790))
    fine = (blur(core, 2)-blur(core, 4)).std()
    broad = (blur(core, 8)-blur(core, 16)).std()
    edge = np.percentile(np.hypot(*np.gradient(blur(rim, 1.5))), 99)
    return fine, broad, edge


for i in range(28):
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

    # Long, evenly spaced stripes survive averaging across columns. Check
    # curvature in the affected patch beside the tower and in the RSS ice veil.
    bands = {
        14: ((230,213,300,270), 1.7),
        19: ((0,60,960,155), .45),
        26: ((345,264,555,374), .35),
    }
    if i in bands:
        patch, limit = bands[i]
        rows = np.asarray(image.crop(patch).convert('L')).mean(axis=1)
        assert np.abs(np.diff(rows, n=2)).mean() < limit, 'Horizontal banding'

    if i == 15:
        storm = np.asarray(image.convert('L'), dtype=float)
        # Trace the bright top above the column. Allow local bumps but
        # reject a rounded cumulus crown or a missing span of the lid.
        cap = storm[:225, 100:370] > 160
        assert cap.any(axis=0).mean() > .97, 'Broken anvil canopy'
        low, high = np.percentile(cap.argmax(axis=0), [5, 95])
        assert high-low < 16, 'Anvil canopy lost its flat profile'
    if i in (16, 17, 18):
        delta = np.abs(np.asarray(image.convert('L')) - storm)
        if i == 16:
            assert delta[140:220,110:430].mean() > 25, 'Tower missing above the low deck'
        elif i == 17:
            assert delta.mean() > 5, 'No evolution after 30 minutes'
        else:
            assert delta.mean() < .1, 'Weather jumps across the cycle boundary'

    if 22 <= i <= 25:
        # Suppress pixel-scale noise before measuring the strongest edges.
        # Exclude the horizon, where thin distant layers can inflate contrast.
        luma = image.convert('L')
        smooth = np.asarray(luma.filter(ImageFilter.GaussianBlur(1.5)), dtype=float)
        contrast = np.quantile(np.hypot(*np.gradient(smooth[:410])), .99)
        if i == 22:
            half = np.asarray(luma, dtype=float)
            assert contrast > 9, 'Backlit cumulus lost its defined rim'
        if i == 23:
            error = np.abs(half - np.asarray(luma, dtype=float)).mean()
            assert error < 4, 'Half-resolution reconstruction diverged from reference'
        if i == 24:
            soft = contrast
        if i == 25:
            assert contrast > soft * 1.15, 'Expected crisper crowns in the growing bank'

    if i == 26:
        # Detect pixel-scale speckle and loss of resolved billows separately.
        # A blurred wall could pass the noise test on its own.
        pixels = np.asarray(image.convert('L'), dtype=float)
        assert grain(pixels) < 1.35, 'Noisy storm wall'
        assert edge_strength(pixels) > 8, 'Washed-out storm wall'


def frame(index):
    path = Path(f'.build/view{index}.rgba')
    image = Image.frombytes('RGBA', (960, 540), path.read_bytes())
    assert image.getextrema()[3] == (255, 255)
    image.save(path.with_suffix('.png'))
    return np.asarray(image.convert('L'), dtype=float)


cold, settled = frame(28), frame(45)
print('Storm grain, first and settled frames', grain(cold), grain(settled))
assert grain(settled) < .7 * grain(cold), 'No improvement from temporal accumulation'
assert edge_strength(settled) > .90 * edge_strength(cold), 'Temporal filter softened the billows'
assert np.abs(frame(44) - settled).mean() < .9, 'Stationary camera flicker'
# A .008 radian change in pitch moves features down about 12 pixels.
for index in (46, 47):
    moved = frame(index)
    error = np.abs(moved[162:482, 50:-50] - settled[150:470, 50:-50]).mean()
    assert error < 1.5, 'Camera motion left a trail'
assert frame(48).max() <= 129, 'History leaked through foreground depth'
uncovered = frame(49)
assert np.abs(uncovered - cold).mean() < 6, 'Clouds missing after foreground cleared'
assert grain(uncovered) < grain(cold)*1.25, 'Uncovered pixels reused the wrong filter'
assert np.array_equal(frame(50), cold), 'History persisted across skipped render event'
assert np.abs(frame(51) - cold).mean() > 5, 'Time warp did not change weather'
assert np.array_equal(frame(52), cold), 'History persisted across time warp'


# Each pair starts with empty history, fixed weather and the same camera.
beams = frame(53) - frame(54)
assert np.percentile(beams, 5) < -2 and np.percentile(beams, 95) > 5, 'No sun and shadow separation'
bounce = frame(55) - frame(56)
assert bounce.min() >= -1 and np.percentile(bounce, 95) > 6, 'Weak or negative surface return'
assert np.array_equal(frame(57), frame(58)), 'Unlit ground or air emitted light'

# Average opacity at four longitudes. Restrict measurements to a
# central strip to avoid the increased optical path at the limb.
for start in (59, 63):
    planet = np.mean([frame(i) for i in range(start, start+4)], axis=0)
    rows = planet[:, 365:595].mean(axis=1)
    profile = (rows[:270][::-1]+rows[270:])/(2*255)
    tropical, dry, tracks = profile[:40].mean(), profile[105:155].mean(), profile[185:225].mean()
    print('Tropical, subtropical and storm track opacity', tropical, dry, tracks)
    assert tropical > dry+.025 and tracks > dry+.08, 'Missing cloud belts'
assert np.abs(frame(67)-frame(68)).mean() > 4, 'Static global weather'


# Flight and map cameras use the same weather in orbit. Exercise both
# render targets, a foreground object, hot config changes and time warp.
orbit = frame(90)
assert orbit.std() > 10, 'Missing low orbit deck'
assert np.array_equal(orbit, frame(91)), 'Map and flight cloud fields differ'
assert np.abs(bank_average(orbit)-bank_average(frame(92))).mean() < 6, 'Reduced map resolution changed the weather'
assert frame(93).max() <= 90, 'Orbital clouds leaked through foreground depth'
assert frame(94).mean() > orbit.mean()+10, 'Stale orbital cache after coverage change'
assert np.abs(frame(95)-orbit).mean() < .1, 'Orbital cycle did not wrap'
assert np.abs(frame(96)-frame(97)).mean() < .1, 'Weather jumped across a cache update'
assert np.abs(frame(98)-orbit).mean() > 5, 'Stale weather after time warp'
assert frame(99).std() > 10, 'Missing deck in orbital transition'
assert np.abs(frame(100)-frame(101)).mean() < 2, 'Visible jump at orbital handoff'
assert min(frame(102).std(),frame(103).std()) > 4, 'Missing texture-only clouds'


# The anvil projects to the right onto a separate low cloud. Compare the
# same patch without the storm and guard against darkening the whole sky.
storm, clear = frame(69), frame(70)
shaded, exposed = (image[320:405, 520:695] for image in (storm, clear))
print('Bank luminance and contrast, shaded and exposed',
      *np.round([shaded.mean(), shaded.std(), exposed.mean(), exposed.std()], 2))
assert exposed.mean() - shaded.mean() > 25, 'Missing anvil shadow on the lower bank'
assert 3 < shaded.std() < .8 * exposed.std(), 'Lost relief or excessive contrast under the anvil'
assert np.abs((storm-clear)[160:255, 775:915]).mean() < 8, 'Shadow spilled onto a sunlit bank'


# Count continuous cloudy runs in rows and columns, including runs
# crossing a frame edge. Ignore single-pixel holes and wisps.
pixels = starts = 0
for index in range(71, 79):
    opacity = Image.fromarray(frame(index).astype('uint8'))
    mask = np.asarray(opacity.filter(ImageFilter.GaussianBlur(3))) >= 128
    pixels += mask.sum()
    for axis in (0, 1):
        starts += np.count_nonzero(np.diff(mask.astype(np.int8), axis=axis, prepend=0) > 0)
fraction = pixels / (8 * 960 * 540)
width = 2 * pixels / max(1, starts)
print('Low bank coverage and mean run length in pixels', round(fraction, 3), round(width, 1))
assert .16 < fraction < .38, 'Unexpected low cloud coverage'
assert 72 < width < 150, 'Low clouds fragmented or merged into a sheet'


assert frame(79).std() > 20, 'Missing stratocumulus bank'


# Read density from vertical sections in the same moving frame as flight.
# Measure cloud extent above sea level. Require two substantial layers
# separated by clear air, not just two isolated samples of turbulence.
for start, ceiling in ((80, 8950), (84, 12500)):
    sections = [frame(i)[::-1].T > 25 for i in range(start, start+4)]
    ordinary = np.concatenate(sections[:3])
    wet = sections[3]
    dz = ceiling / ordinary.shape[1]
    bases, tops, separated = [], [], 0
    for column in ordinary:
        edges = np.flatnonzero(np.diff(column.astype(int), prepend=0, append=0))
        runs = edges.reshape(-1, 2) * dz
        runs = runs[runs[:, 1] - runs[:, 0] >= 150]
        if not len(runs):
            continue
        if runs[0, 0] < 3500:
            bases.append(runs[0, 0])
            tops.append(runs[0, 1])
        if np.any(runs[1:, 0] - runs[:-1, 1] > 500):
            separated += 1
    print('Low layer base and top percentiles (m), separated columns, fog columns',
          np.round(np.percentile(bases, [10, 90])), np.round(np.percentile(tops, [10, 90])),
          separated, ordinary[:, 0].sum())
    assert len(bases) > 250 and np.ptp(np.percentile(bases, [10, 90])) > 900
    assert np.ptp(np.percentile(tops, [10, 90])) > 1100, 'Uniform low cloud ceiling'
    assert separated >= 12, 'Missing separated cloud layers'
    assert ordinary[:, 0].mean() < .05 and wet[:, 0].mean() > .03, 'Unexpected surface fog'
    assert not any(section[:, -1].any() for section in sections), 'Shell cut a cloud top'


def ring_contrast(view, pitch):
    # Project to angle from local vertical. A clipped sampling lattice
    # draws arcs of equal angle even when nadir is outside the image.
    h, w = view.shape
    y, x = np.ogrid[:h, :w]
    x, y = (x+.5-w/2)*1.9/w, (y+.5-h/2)*1.9/w
    cosine = (np.sin(pitch)+np.cos(pitch)*y)/np.sqrt(1+x*x+y*y)
    radius = (np.arccos(np.clip(cosine, -1, 1))*1000).astype(int).ravel()
    profile = np.bincount(radius, view.ravel()) / np.maximum(np.bincount(radius), 1)
    def smooth(n):
        return np.convolve(profile, np.ones(n)/n, mode='same')
    patch = slice(100, 470) if pitch > 1 else slice(600, 860)
    return (smooth(5)-smooth(27))[patch].std()


# Keep lossless, unscaled readbacks for inspection at 1:1. Test both
# the shipping sample count and a longer march without reconstruction.
for index in (19, 22, 26, 27, 53, 79, 88, 89):
    views = {}
    for mode in ('default', 'native', 'fine'):
        path = Path(f'.build/detail{index}-{mode}.rgba')
        assert path.stat().st_size == 1920*1080*4
        image = Image.frombytes('RGBA', (1920, 1080), path.read_bytes())
        assert image.getextrema()[3] == (255, 255)
        image.save(path.with_suffix('.png'))
        views[mode] = np.asarray(image.convert('L'), dtype=float)
    if index in (88, 89):
        for mode, view in views.items():
            ripple = ring_contrast(view, np.pi/2 if index == 88 else .54)
            print('1080p arc contrast', index, mode, round(ripple, 4))
            assert view.std() > 2 and ripple < (.028 if index == 88 else .06), 'Downward view is blank or banded'
    if index == 79:
        for mode, view in views.items():
            fine, broad, edge = deck_detail(Image.fromarray(view.astype('uint8')))
            print('1080p deck texture, relief and rim', mode, *np.round([fine, broad, edge], 2))
            assert 1 < fine < 2.35 and broad > 3.2, 'Deck is too flat or has excessive fine texture'
            assert edge > 11, 'Softening the deck blurred its outline'
    if index == 27:
        # Check the high-contrast edge of the anvil at actual pixel size.
        for mode in ('native', 'fine'):
            crop = views[mode][450:865, 765:1261]
            grain_level = np.abs(np.diff(crop, n=2, axis=1)).mean()
            print('1080p wall grain', mode, round(grain_level, 3))
            assert grain_level < 1.05, 'Excessive grain on the native storm wall'
            smooth = np.asarray(Image.fromarray(crop.astype('uint8')).filter(ImageFilter.GaussianBlur(1.4)), float)
            assert np.percentile(np.hypot(*np.gradient(smooth)), 99) > 6, 'Native wall detail lost'
    for mode in ('default', 'native'):
        error = np.abs(views[mode]-views['fine']).mean()
        print('1080p', index, mode, 'mean absolute error vs native 160 steps', round(error, 3))
        assert error < 8, 'Clouds diverged from high-sample reference'


if '--uhd' in sys.argv:
    # Compare the native 4K output to 8K and 16K marches reduced to 4K.
    # The crops include fine silhouettes as well as low-contrast walls.
    for index, box in [(26, (980, 550, 2580, 1770)), (27, (1530, 900, 2522, 1730)),
                       (53, (1060, 920, 2840, 1760)), (79, (580, 1250, 2250, 2140)),
                       (88, (650, 200, 3250, 1960)), (89, (450, 1050, 3300, 2150))]:
        samples = []
        for factor in (1, 2, 4):
            path = Path(f'.build/uhd{index}-{factor}x.rgba')
            assert path.stat().st_size == 3840*2160*4
            image = Image.frombytes('RGBA', (3840, 2160), path.read_bytes())
            assert image.getextrema()[3] == (255, 255)
            image.save(path.with_suffix('.png'), compress_level=2)
            if index in (88, 89):
                ripple = ring_contrast(np.asarray(image.convert('L'), dtype=float), np.pi/2 if index == 88 else .54)
                print('4K arc contrast', index, factor, round(ripple, 4))
                assert ripple < (.028 if index == 88 else .06), 'Supersampled image is banded'
            samples.append(np.asarray(image.crop(box).convert('L'), dtype=float))
        native, double, reference = samples
        mae = [np.abs(layer-reference).mean() for layer in (native, double)]
        print('4K', index, 'mean absolute errors at 1x and 2x', *np.round(mae, 3))
        assert mae[1] <= mae[0] + .1 and mae[0] < 5, '4K detail did not converge'
        # Remove the high-resolution signal before measuring pixel noise.
        noise = (native-reference).std()
        print('4K', index, 'residual standard deviation', round(noise, 3))
        assert noise < 2.5, '4K grain above supersampling reference tolerance'
