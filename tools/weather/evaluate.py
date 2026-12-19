"""Compare compact inputs to ERA5 total cover and the shipped orbital control."""
import argparse
from functools import cache
import json
from pathlib import Path
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / '.build/deps'), str(ROOT)]
import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy.ndimage import gaussian_filter, map_coordinates

import build

WORK = ROOT / '.build/weather'
EXE = WORK / 'probe.exe'
SITES = {'Cape Canaveral': (28.5, -80.6), 'Baikonur': (45.9, 63.3), 'Kourou': (5.2, -52.8)}
LAT = 90 - (np.arange(720)+.5)*.25
LON = (np.arange(1440)+.5)*.25-180
AREA = np.cos(np.radians(LAT))[:, None]


def compile_probe():
    WORK.mkdir(parents=True, exist_ok=True)
    subprocess.run([*build.compiler(), 'tools/weather/probe.cpp', '-ld3dcompiler_47',
                    '-ld3d11', '-o', EXE], check=True)


def centers(field):
    """Move nodes to cell centers, including the wrapped longitude interval."""
    if field.shape != (721, 1440) or not np.isfinite(field).all():
        raise ValueError('Expected a finite 0.25 degree ERA5 field')
    pair = np.roll(field[1:]+field[:-1], 720, axis=1)
    return (pair + np.roll(pair, -1, axis=1))*.25


def shrink(field, rows):
    if not 1 <= rows <= 720 or 720 % rows:
        raise ValueError('Height must divide 720')
    block = 720//rows
    weighted = (field*AREA).reshape(rows, block, 2*rows, block)
    return weighted.mean(axis=(1, 3))/AREA.reshape(rows, block).mean(axis=1)[:, None]


def pack(inputs, rows):
    """Quantize after area averaging. Cover is linear, condensate and CAPE use sqrt."""
    def get(name):
        return shrink(inputs[name], rows)

    layers = [get(k) for k in ('low', 'mid', 'high')]
    for name, limit in [('liquid', 1), ('ice', 1), ('cape', 4000)]:
        layers.append(np.sqrt(np.clip(get(name)/limit, 0, 1)))
    layers += [(get(k)*4+128)/255 for k in ('u', 'v')]
    raw = np.rint(np.clip(layers, 0, 1)*255).astype('u1')
    return raw.reshape(2, 4, rows, 2*rows).transpose(0, 2, 3, 1).tobytes()


def compact(data):
    """Four bits per channel. Reserve code 8 for still air in both wind channels."""
    pair = np.frombuffer(data, 'u1').reshape(2, -1, 4).astype('f')
    values = np.rint(pair/17)
    values[1, :, 2:] = np.clip(np.rint(pair[1, :, 2:]/16), 0, 15)
    values = values.astype('u1')
    return ((values[0] << 4) | values[1]).tobytes()


def expand(data):
    packed = np.frombuffer(data, 'u1').reshape(-1, 4)
    first = (packed >> 4)*17
    second = (packed & 15)*np.array([17, 17, 16, 16], 'u1')
    return first.tobytes()+second.tobytes()


def overlap(low, mid, high):
    return .35*np.maximum(np.maximum(low, mid), high)+.65*(1-(1-low)*(1-mid)*(1-high))


def upsample(values):
    """Match GPU bilinear sampling on a twice as dense grid of cell centers."""
    rows, cols = values.shape
    y, x = np.indices((2*rows, 2*cols))*.5-.25
    return map_coordinates(values, [y.clip(0, rows-1), x], order=1, mode='grid-wrap')


def smooth(field, sigma):
    return gaussian_filter(field, sigma, mode=('nearest', 'wrap'))


# Symmetric nonlinear codes with an exact neutral value. Decode BEFORE filtering.
LEVELS = np.array([-127,-94,-66,-44,-27,-14,-5,0,5,14,27,44,66,94,127])


def regional_band(inputs, base, rows=180):
    target = overlap(*(shrink(inputs[k], 2*rows) for k in ('low', 'mid', 'high')))
    return encode_band(target, base, rows)


def encode_band(target, base, rows):
    coarse = np.frombuffer(base, 'u1').reshape(2, rows, 2*rows, 4)[0]/255.
    predicted = overlap(*(upsample(coarse[..., i]) for i in range(3)))
    # Modest pre-emphasis for edges that bilinear filtering would attenuate.
    delta = target-predicted+.38*(target-smooth(target, .8))
    codes = np.searchsorted((LEVELS[:-1]+LEVELS[1:])*.5, delta*255).astype('u1').ravel()
    return ((codes[::2] << 4) | codes[1::2]).tobytes()


def unpack_band(data):
    packed = np.frombuffer(data, 'u1')
    codes = np.column_stack((packed >> 4, packed & 15))
    return (128+LEVELS[codes]).astype('u1').tobytes()


@cache
def volume():
    if build.NOISE.exists():
        noise = build.NOISE.read_bytes()
    else:
        from tools.bake import bake
        noise = bake().tobytes()
    if len(noise) != 128**3*4:
        raise ValueError('Invalid noise volume')
    return noise


def render(data, rows, software=False, band=b'', original=False):
    if len(data) != 16*rows*rows or (band and len(band) != 4*rows*rows):
        raise ValueError('Expected two complete RGBA maps and an optional half-degree band')
    defines = f'#define REGIONAL {int(bool(band))}\n#define ORIGINAL {int(original)}\n'
    src = (build.SOURCE/'asvc.hlsl').read_bytes()+b'\n'+defines.encode()+Path(__file__).with_name('probe.hlsl').read_bytes()
    out = subprocess.run([EXE, str(rows), str(len(src)), str(int(software)), str(int(bool(band)))],
                         input=src+b'\0'+volume()+data+unpack_band(band), stdout=subprocess.PIPE, check=True)
    return np.frombuffer(out.stdout, np.uint8).reshape(720, 1440, 4)/255.


def mean(values):
    return float(np.average(values, weights=np.broadcast_to(AREA, values.shape)))


def stats(field):
    # Use area weights at the native grid. The filter widths are angular.
    stats = dict(cover=mean(field), clear=mean(field<.1), overcast=mean(field>.9))
    for degrees in (1, 5, 15):
        coarse = shrink(field, 180//degrees)
        w = np.cos(np.radians(90-(np.arange(180//degrees)+.5)*degrees))
        stats[f'contrast_{degrees}deg'] = float(np.sqrt(np.average(
            ((coarse-mean(field))**2).mean(axis=1), weights=w)))
    for axis, label in [(0, 'north'), (1, 'east')]:
        delta = abs(field - np.roll(field, 4, axis=axis))
        if axis == 0:
            delta[:4] = 0
        stats[f'{label}_1deg'] = mean(delta)
    return stats


def scores(field, truth):
    delta = abs(field-truth)
    result = {'mae': mean(delta), 'stats': stats(field)}
    # Same window as the 1:1 Atlantic crop.
    crop = np.s_[200:540, 400:800]
    result['atlantic_mae'] = float(np.average(delta[crop].mean(axis=1), weights=AREA[200:540, 0]))
    for site, (lat, lon) in SITES.items():
        mask = (abs(LAT[:, None]-lat)<2) & (abs(LON-lon)<2)
        result[site] = mean(delta*mask)/mean(mask)
    return result


def save_gray(path, array):
    im = Image.fromarray(np.rint(array*255).astype('u1'))
    im.save(path)
    return im


def gallery(dest, stamp, views):
    """A side-by-side diagnostic sheet. Save each full-res field separately."""
    canvas = Image.new('RGB', (1500, 892), '#101923')
    draw = ImageDraw.Draw(canvas)
    try:
        title = ImageFont.truetype('arialbd.ttf', 28)
        label = ImageFont.truetype('arial.ttf', 19)
    except OSError:
        title, label = ImageFont.load_default(28), ImageFont.load_default(19)
    subtitle = stamp.replace('T', '  ')+' UTC' if stamp else 'Seasonal climate and individual weather'
    draw.text((20, 12), 'ASVC   /   EARTH WEATHER                     '+subtitle,
              fill='#e9f4fb', font=title)
    for i, (key, caption, field) in enumerate(views):
        x, y = 20+740*(i%2), 60+411*(i//2)
        draw.text((x, y), caption, fill='#9ed9ed', font=label)
        im = save_gray(dest/(key+'.png'), field)
        canvas.paste(im.resize((720, 360), Image.Resampling.LANCZOS), (x, y+30))
    canvas.save(dest/'comparison.png')


def globe(field, size=680, longitude=40, latitude=-20):
    """Orthographic projection of an unlit field, centered near the Indian Ocean."""
    y, x = (np.indices((size, size), dtype=float)+.5)*2/size-1
    z = np.sqrt(np.maximum(0, 1-x*x-y*y))
    tilt = np.radians(latitude)
    lat = np.arcsin(np.clip(z*np.sin(tilt)-y*np.cos(tilt), -1, 1))
    lon = np.arctan2(x, z*np.cos(tilt)+y*np.sin(tilt))+np.radians(longitude)
    rows = np.clip((90-np.degrees(lat))*4-.5, 0, 719)
    cols = (np.degrees(lon)+180)*4-.5
    values = map_coordinates(field, [rows, cols], order=1, mode='grid-wrap')
    return np.where(z > 0, values, 0)


def placement(field, truth):
    """Only these aggregated maps drive the weather placement checks."""
    result = {}
    for degrees in (1, 5):
        rows = 180//degrees
        prediction, target = shrink(field, rows), shrink(truth, rows)
        weights = AREA.reshape(rows, -1).mean(axis=1)[:, None]
        error = abs(prediction-target)
        result[f'mae_{degrees}deg'] = float(np.average(error.mean(axis=1), weights=weights[:, 0]))
        if degrees == 1:
            partial = (target >= .2) & (target <= .8)
            result['partial_1deg'] = float(np.average(error, weights=partial*weights)) if partial.any() else None
    return result


def band_scores(field, truth):
    """Measure structure separately inside partly cloudy areas."""
    mid = (truth >= .2) & (truth <= .8)
    def local(x):
        return mean(x*mid)/mean(mid)

    def bands(x):
        smoothed = smooth(x, 1)
        return smoothed-smooth(x, 5), x-smoothed

    regional, fine = bands(field)
    ref, ref_fine = bands(truth)
    return dict(partial_mae=local(abs(field-truth)),
                band_mae=local(abs(regional-ref)),
                fine_mae=local(abs(fine-ref_fine)),
                fine_rms_ratio=np.sqrt(local(fine**2)/local(ref_fine**2)))


def crop_sheet(dest, fields):
    # Keep a common 1:1 Atlantic crop, 100 W to 0 E, 40 N to 45 S.
    sheet = Image.new('RGB', (836, 752), '#101923')
    draw = ImageDraw.Draw(sheet)
    try:
        label = ImageFont.truetype('arial.ttf', 18)
    except OSError:
        label = ImageFont.load_default(18)
    for i, (caption, field) in enumerate(fields):
        x, y = 12+412*(i%2), 8+374*(i//2)
        draw.text((x, y), caption, fill='#9ed9ed', font=label)
        sheet.paste(Image.fromarray(np.rint(field[200:540, 400:800]*255).astype('u1')), (x, y+26))
    sheet.save(dest/'atlantic.png')


def evaluate(path, compare):
    with np.load(path, allow_pickle=False) as archive:
        data = {k: centers(archive[k]) for k in archive.files}
    truth = data.pop('reference')
    dest = WORK/path.stem
    dest.mkdir(exist_ok=True)
    report = {'utc': path.stem, 'reference': stats(truth), 'cases': {}}
    crops = []
    for name, rows in [(str(n), n) for n in (45, 90, 180, 360)] + [
            ('original', 180), ('180_compact', 180), ('regional', 180)]:
        if name.isdigit():
            stored = payload = pack(data, rows)
        else:
            stored = compact(base)
            payload = expand(stored)
        band = regional_band(data, payload) if name == 'regional' else b''
        options = dict(band=band, original=name == 'original')
        raw = render(payload, rows, **options)
        field, opacity, convection, control = raw.transpose(2, 0, 1)
        entry = scores(field, truth)
        entry['placement'] = placement(field, truth)
        entry.update(band_scores(field, truth))
        entry.update(bytes=len(stored)+len(band),
                     zlib_bytes=len(zlib.compress(stored, 9))+(len(zlib.compress(band, 9)) if band else 0))
        if compare:
            diff = abs(raw-render(payload, rows, software=True, **options))
            entry['warp_mean_difference'] = float(diff.mean())
            if diff.mean() > .005:
                raise RuntimeError('Hardware and software rasterization diverged')
        report['cases'][name] = entry
        print(path.stem, name, 'MAE', round(entry['mae'], 4),
              'KiB', round(entry['zlib_bytes']/1024, 1), flush=True)
        if name == '180':
            base, full_opacity = payload, opacity
        if name == '180_compact':
            entry['opacity_mae_vs_8bit'] = mean(abs(opacity-full_opacity))
        if name == 'original':
            crops.append(('Previous prototype', field))
            save_gray(dest/'previous.png', field)
            save_gray(dest/'previous_opacity.png', opacity)
        if name == '180_compact':
            crops.append(('Revised detail, same storage', field))
        if band:
            (dest/'conditions.bin').write_bytes(stored)
            (dest/'regional.bin').write_bytes(band)
            save_gray(dest/'convection.png', convection)
            save_gray(dest/'globe.png', globe(opacity))
            crop_sheet(dest, crops+[('Revised detail + regional band', field), ('ERA5 total cloud fraction', truth)])
            gallery(dest, path.stem, [
                ('control', 'Current ASVC   /   distant low deck, fixed time', control),
                ('reference', 'ERA5   /   total cloud fraction', truth),
                ('cover', 'Prototype   /   360 x 180 conditions + 720 x 360 regional band', field),
                ('opacity', 'Prototype   /   unlit opacity including ice and water', opacity)])
    report['control_low_deck_only'] = stats(control)
    (dest/'scores.json').write_text(json.dumps(report, indent=2), encoding='utf8')
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--compile', action='store_true')
    parser.add_argument('--compare-warp', action='store_true', help='check the D3D11 software rasterizer')
    args = parser.parse_args()
    if args.compile:
        compile_probe()
    if not EXE.exists():
        raise SystemExit('Run evaluate.py with --compile first')
    files = sorted((WORK/'input').glob('*.npz'))
    if not files:
        raise SystemExit('Run tools/weather/fetch.py first')
    summaries = [evaluate(path, args.compare_warp) for path in files]
    (WORK/'summary.json').write_text(json.dumps(summaries, indent=2), encoding='utf8')
