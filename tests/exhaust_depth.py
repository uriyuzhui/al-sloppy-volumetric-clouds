"""Opt-in 1440p stock exhaust GPU experiment. Run build.py first.

Requires the packaged 1962-63 replay, built noise volume, Zig, NumPy and Pillow.
The first run compiles several large D3D11 shaders. All results stay under .build.
"""
import argparse
import csv
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import build
import numpy as np
from PIL import Image, ImageDraw, ImageFont

OUT = build.CACHE / 'runs' / 'exhaust-depth'
# Camera distance, altitude, pitch in radians. Last row is a depth control.
SCENES = [(300, 1050, 0), (300, 3500, 0), (900, 3500, 0),
          (3000, 3500, 0), (100, 3500, 0), (900, 3500, -.32),
          (900, 1050, 0), (3000, 1050, 0)]
MODES = ('512 m', 'per fragment', '4x4 per particle', 'Particle center')


def inputs():
    # Instrument the benchmark copy only. Keep the production shader byte-identical
    # for normal draws and fail on source drift rather than silently using scene Z.
    src = b'#define ASVC_EARTH 1\n' + (build.SOURCE / 'asvc.hlsl').read_bytes()
    (OUT / 'earth.hlsl').write_bytes(src)
    code = src.decode().replace('\r\n', '\n')
    for old, new in [
        ('Result Volume(Raster r) {', 'Result VolumeTo(Raster r,float z) {'),
        ('    float z = flightDepth(int2(r.uv*target.xy));', ''),
        ('return Volume(r);', 'return VolumeTo(r,flightDepth(int2(r.uv*target.xy)));'),
    ]:
        if code.count(old) != 1:
            raise RuntimeError('Check the flight shader depth hook: ' + old)
        code = code.replace(old, new)
    particle = (code + '\n' + Path('tests/exhaust_depth.hlsl').read_text()).encode()
    (OUT / 'particle.hlsl').write_bytes(particle)
    (OUT / 'tile.hlsl').write_bytes(particle + Path('tests/exhaust_tiles.hlsl').read_bytes())

    # Single Acapello ascent snapshot. Positions relative to the vessel in camera
    # axes, diameter in metres, alpha, additive flag. No textures or KSP shaders.
    with np.load('tests/exhaust_acapello.npz') as f:
        capture = f['particles'].astype(float)
    assert capture.shape == (1744, 6) and np.isfinite(capture).all()
    for i, (distance, height, pitch) in enumerate(SCENES):
        a = capture.copy()
        a[:, 2] += distance
        if i == 5:
            # Three equal angular widths, same particle profile at different depths.
            a = np.array([(x*z, y*z, z, .032*z, .16, 1)
                          for x, z in [(-.09, 300), (0, 6000), (.09, 30000)]
                          for y in np.arange(-.42, .441, .005)])
        # Reject wholly invisible quads before paying for any tile integrals.
        keep = ((np.abs(a[:, 0]) < 1.0264*a[:, 2] + .5*a[:, 3]) &
                (np.abs(a[:, 1]) < .57735*a[:, 2] + .5*a[:, 3]) & (a[:, 4] > 1/1024))
        a = a[keep]
        a = a[np.argsort(-a[:, 2])]
        with (OUT / f'scene-{i}.bin').open('wb') as f:
            f.write(struct.pack('<fffI', pitch, height, .45, len(a)))
            f.write(a.astype('<f4').tobytes())


def report(aa):
    t = np.loadtxt(OUT / f'timing-{aa}.csv', delimiter=',', skiprows=1)
    assert np.isfinite(t).all() and (t[:, 4:] >= 0).all()
    font = ImageFont.truetype('C:/Windows/Fonts/segoeui.ttf', 16)
    sheet = Image.new('RGB', (1630, 100+len(SCENES)*258), '#182330')
    detail = Image.new('RGB', (1196, 1250), '#182330')
    draw = ImageDraw.Draw(detail)
    draw.text((16, 10), f'Kerbin ERA5  /  2560 x 1440  /  {aa} sample(s)  /  1:1 crops, successive stationary frames', font=font)
    for col, method in enumerate(MODES):
        draw.text((146+262*col, 46), method, font=font)
    crops = {2: (78, 1152, 703, '900 m\nabove bank'), 6: (468, 1152, 715, '900 m\nin cloud'),
             5: (858, 1275, 478, '6 and 30 km\ncontrol')}
    pen = ImageDraw.Draw(sheet)
    pen.text((16, 10), f'Kerbin ERA5  /  2560 x 1440  /  {aa} sample(s)  /  32 steps, divisor 2  /  50% crops', font=font)
    for i, title in enumerate((*MODES, '4x4 error x8', 'Center error x8')):
        pen.text((174+i*242, 56), title, font=font)
    with (OUT / f'summary-{aa}.csv').open('w', newline='') as f:
        writer = csv.writer(f)
        writer.writerow(['case','mode','n','fx_median_ms','fx_p95_ms','total_median_ms','total_p95_ms',
                         'paired_fx_delta_ms','paired_total_delta_ms','paired_total_p95_ms'])
        for i, (distance, height, _) in enumerate(SCENES):
            y = 88+i*258
            name = f'{distance} m away\n{height} m altitude' if i != 5 else 'Depth control\n0.3 / 6 / 30 km'
            pen.multiline_text((12, y+90), name, font=font, spacing=7)
            images = []
            for m, title in enumerate(MODES):
                r = t[(t[:, 0] == i) & (t[:, 3] == m)]
                assert len(r) and np.array_equal(r[:, 2], np.arange(len(r)))
                if m == 0:
                    baseline = r
                delta = r[:, 5:] - baseline[:, 5:]
                vals = [*np.percentile(r[:, 5], [50, 95]), *np.percentile(r[:, 6], [50, 95]),
                        np.median(delta[:, 0]), *np.percentile(delta[:, 1], [50, 95])]
                writer.writerow([i, title, len(r), *np.round(vals, 5)])
                print(aa, i, title, 'FX, total, added total (ms)', np.round(np.array(vals)[[0,2,5]],3))
                buf = (OUT / f'view-{aa}-{i}-{m}.rgba').read_bytes()
                assert len(buf) == 2560*1440*4
                im = Image.frombytes('RGBA', (2560,1440), buf).convert('RGB')
                if i in crops:
                    row, left, top, label = crops[i]
                    if not m:
                        draw.multiline_text((13, row+134), label, font=font)
                    detail.paste(im.crop((left, top, left+256, top+380)), (146+m*262, row))
                images.append(np.asarray(im, dtype=np.int16))
            for m in (2,3):
                err = np.abs(images[1]-images[m])
                images.append(np.minimum(255, err*8))
            top = 500 if i==5 else 920 if i==4 else 700
            for m, a in enumerate(images):
                crop = Image.fromarray(a[top:top+492,1048:1512].astype(np.uint8))
                sheet.paste(crop.resize((232,246)), (174+m*242,y))
    sheet.save(OUT / f'comparison-{aa}.png')
    detail.save(OUT / f'close-{aa}.png')


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--trials', type=int, default=60)
    ap.add_argument('--samples', nargs='+', type=int, choices=(1,8), default=[1,8])
    ap.add_argument('--report-only', action='store_true')
    args = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    if not args.report_only:
        if args.trials < 4 or args.trials % 4:
            ap.error('Use a positive multiple of four to balance the order of the four draws.')
        inputs()
        subprocess.run([*build.compiler(), 'tests/exhaust_depth.cpp', '-ld3dcompiler_47',
                        '-ld3d11', '-o', OUT/'probe.exe'], check=True)
    for samples in args.samples:
        if not args.report_only:
            subprocess.run([OUT/'probe.exe', str(samples), str(args.trials)], check=True)
        report(samples)
