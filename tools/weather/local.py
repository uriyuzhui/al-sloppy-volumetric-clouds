"""Render local cloud volumes without scoring silhouettes against the global grid."""
import argparse
import json
from pathlib import Path
import subprocess

import evaluate as wx
import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter

SNAPSHOT = '2017-09-08T12'
# Longitude, latitude, camera altitude m, pitch degrees. North is ahead or up.
VIEWS = {
    'broken': (-25.5, -10.5, 8500, -38),
    'deck': (-4.5, -10.5, 8500, -38),
    'growing': (-9.5, 9.5, 9700, -33),
    'nadir': (-4.5, -10.5, 11200, -90),
    'overcast': (-81.5, -17.5, 8500, -38),
    'cape': (-80.5, 29.5, 9700, -33),
}
SYNTHETIC_VIEWS = {
    **VIEWS,
    # The default synthetic day is clear north of the Cape.
    'cape': (-80.5, 26.5, 9700, -33),
    'broken': (-20., -10.5, 8500, -38),
    'growing': (-3.5, 6.5, 9700, -33),
    'deck': (-3., -10.5, 8500, -38),
    'nadir': (-3., -10.5, 11200, -90),
    'deck_nadir': (-12., -10.5, 11200, -90),
}
BENCH_VIEWS = {**VIEWS, 'beneath': (-6.5, -12.5, 240, 35)}


def camera(view, width):
    lon, lat, height, pitch = view
    lon, lat, pitch = np.radians([lon, lat, pitch])
    up = np.array([np.cos(lon)*np.cos(lat), np.sin(lat), np.sin(lon)*np.cos(lat)])
    east = np.array([-np.sin(lon), 0, np.cos(lon)])
    north = np.cross(east, up)
    # Match the 16 float4s of the production Frame constant buffer.
    p = np.zeros((16, 4), '<f4')
    p[0] = [*(up*(6371000+height)), 6371000]
    p[1] = [*(east*.88), .1]
    p[2] = [*((up*np.cos(pitch)-north*np.sin(pitch))*.495), 3000000]
    p[3, :3] = north*np.cos(pitch)+up*np.sin(pitch)
    p[4, :3] = east*.72+up*.48+north*np.sqrt(1-.72**2-.48**2)
    p[5] = [1350, 6900, .36, .0017]
    p[6] = [1.65, 160, 0, 0]
    p[7] = [1, 0, 0, 12500]
    p[9] = [width, width*9//16, 1, 0]
    p[11, :3], p[12, :3], p[13, :3] = east, north, up
    return p


def shader():
    # Substitute only the weather provider in memory. All density samples,
    # optical depth, lighting, and ray integration come from the game file.
    src = (wx.build.SOURCE/'asvc.hlsl').read_bytes()
    hook = b'return weatherAt(n,fronts(n),style.z);'
    if src.count(hook) != 1:
        raise ValueError('Check the flight weather provider before rendering')
    src = b'float4 localWeather(float3 n);\n'+src.replace(hook, b'return localWeather(n);')
    return src+b'\n'+Path(__file__).with_suffix('.hlsl').read_bytes()


def render(folder, views, width, benchmark=False, cached=False):
    if not (16 <= width <= 2048 and width % 16 == 0):
        raise ValueError('Expected a multiple of 16 up to 2048')
    src = shader()
    base = wx.expand((folder/'conditions.bin').read_bytes())
    band = wx.unpack_band((folder/'regional.bin').read_bytes())
    if len(base) != 518400 or len(band) != 259200:
        raise ValueError('Recreate the compact inputs using evaluate.py')
    params = []
    for view in views.values():
        for size in ((width,) if benchmark else (width, 2*width)):
            frame = camera(view, size)
            frame[15, 2] = int(cached)
            params.append(frame.tobytes())
    result = subprocess.run([wx.EXE, '180', str(len(src)), '0', '1',
                             '--bench' if benchmark else '--local', str(len(params))],
                            input=src+b'\0'+wx.volume()+base+band+b''.join(params),
                            capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors='replace'))
    if benchmark:
        yield from timings(result, width, views)
        return
    offset = 0
    for key in views:
        for size in (width, 2*width):
            pixels = size*(size*9//16)
            image = np.frombuffer(result.stdout, 'u1', count=pixels*4, offset=offset)
            offset += pixels*4
            yield key, size, image.reshape(-1, size, 4)


def timings(result, width, views):
    # GPU timings include the full cache refresh on each cached trial.
    samples = np.array([line.split() for line in result.stderr.splitlines()], float)
    images = np.frombuffer(result.stdout, 'u1').reshape(len(views), 2, -1, 4)
    for index, key in enumerate(views):
        camera_rows = samples[(samples[:, 0] == len(views)-index) & (samples[:, 1] >= 4)]
        stats = {'width': width}
        for flag, name in enumerate(('direct', 'cached')):
            draws = camera_rows[camera_rows[:, 2] == flag, 3:]
            if len(draws) < 5:
                raise ValueError('Insufficient valid GPU timestamp pairs')
            stats[name] = dict(samples=len(draws), median_ms=float(np.median(draws.sum(axis=1))),
                               bake_ms=float(np.median(draws[:, 0])),
                               volume_ms=float(np.median(draws[:, 1])),
                               resolve_ms=float(np.median(draws[:, 2])))
        # Trials 18 and 19 return cached and direct respectively.
        delta = abs(images[index, 0].astype('f')-images[index, 1])/255
        stats.update(rgb_mae=float(delta[:, :3].mean()), alpha_mae=float(delta[:, 3].mean()),
                     rgb_p99=float(np.percentile(delta[:, :3], 99)))
        yield key, stats


def save(path, rgba):
    Image.fromarray(rgba[..., :3]).save(path)


def quality(native, large, allow_clear=False):
    """Measure the same rays at two resolutions without a map or photo target."""
    h, w = native.shape[:2]
    # Box-filter in display space for this diagnostic. Never wrap opposite
    # image edges together, as we would on a longitude grid.
    reduced = large.reshape(h, 2, w, 2, 4).mean(axis=(1, 3), dtype=np.float32)/255
    native = native.astype('f')/255
    opacity = reduced[..., 3]
    cloud = opacity > .1
    rim = cloud & (opacity < .9)
    interior = gaussian_filter(opacity, 4) > .94
    if min(rim.sum(), interior.sum()) < 100:
        if allow_clear:
            return {'skipped': 'Insufficient visible edges or interiors'}
        raise ValueError('Need visible cloud edges and interiors in the test view')

    def detail(rgba):
        y = rgba[..., :3] @ np.array([.21, .72, .07], 'f')
        return gaussian_filter(y, 1)-gaussian_filter(y, 4)

    a, b = detail(native), detail(reduced)
    return dict(mean_opacity=float(opacity.mean()),
                alpha_mae=float(abs(native[..., 3]-opacity).mean()),
                rgb_mae=float(abs(native[..., :3]-reduced[..., :3])[cloud].mean()),
                detail_correlation=float(np.corrcoef(a[cloud], b[cloud])[0, 1]),
                rim_contrast=float(b[rim].std()), interior_contrast=float(b[interior].std()))


def report(folder, frames, views=VIEWS, allow_clear=False):
    dest = folder/'local'
    dest.mkdir(exist_ok=True)
    results = {}
    previews = Image.new('RGB', (864, ((len(views)+1)//2)*243))
    for key, size, rgba in frames:
        save(dest/f'{key}-{size}.png', rgba)
        if size == 1920:
            native = rgba
        else:
            metrics = quality(native, rgba, allow_clear=allow_clear)
            print(key, metrics, flush=True)
            results[key] = metrics
            preview = Image.fromarray(rgba[..., :3]).resize((432, 243), Image.Resampling.LANCZOS)
            i = list(views).index(key)
            previews.paste(preview, (432*(i%2), 243*(i//2)))
            if key == 'deck_nadir':
                crop = rgba[380:1240, 1080:2140]
                save(dest/'deck-crop.png', crop)
                # Fill the last space on the sheet with a native 4K excerpt.
                excerpt = Image.fromarray(crop[275:518, 315:747, :3])
                previews.paste(excerpt, (432, 243*(i//2)))
            if key == 'growing':
                crop = rgba[1270:1756, 800:1664] if views is SYNTHETIC_VIEWS else rgba[260:746, 1030:1894]
                save(dest/'crown.png', crop)
    previews.save(dest/'overview.png')
    (dest/'quality.json').write_text(json.dumps(results, indent=2), encoding='utf8')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--bench', action='store_true')
    mode.add_argument('--synthetic', action='store_true', help='use the latest synoptic.py preview')
    args = parser.parse_args()
    folder = wx.WORK/SNAPSHOT
    if args.synthetic:
        from synoptic import OUTPUT
        views = SYNTHETIC_VIEWS
        report(OUTPUT, render(OUTPUT, views, 1920, cached=True), views, allow_clear=True)
    elif args.bench:
        timings_by_view = dict(render(folder, BENCH_VIEWS, 1920, benchmark=True))
        report_text = json.dumps(timings_by_view, indent=2)
        print(report_text)
        (folder/'benchmark.json').write_text(report_text, encoding='utf8')
    else:
        report(folder, render(folder, VIEWS, 1920, cached=True))
