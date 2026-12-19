"""Seekable Earth weather on the offline D3D11 probe. No historical frames required."""
import argparse
import json
import math
from pathlib import Path
import subprocess

import climate
import evaluate as wx
import numpy as np

DAY = 86400
YEAR = 365.2425*DAY
SLOT = DAY//2
WINDOW = 3*SLOT
RADIUS = 6371000
DEFAULT_SEED = 73129
OUTPUT = climate.WORK/'synthetic'


class Stream:
    """Counter-based SplitMix64 sequence shared with the native time evaluator."""
    mask = (1 << 64)-1

    def __init__(self, seed, epoch, channel):
        self.counter = ((epoch*8+channel) ^ (seed*0xd1342543de82ef95)) & self.mask

    def random(self):
        self.counter = (self.counter+0x9e3779b97f4a7c15) & self.mask
        x = self.counter
        x = ((x ^ (x >> 30))*0xbf58476d1ce4e5b9) & self.mask
        x = ((x ^ (x >> 27))*0x94d049bb133111eb) & self.mask
        return ((x ^ (x >> 31)) >> 11)*2.**-53

    def uniform(self, a, b):
        return a+(b-a)*self.random()


def read_atlas():
    raw = climate.ATLAS.read_bytes()
    if len(raw) != math.prod(climate.SHAPE):
        raise ValueError('Rebuild the Earth atlas with climate.py')
    return np.frombuffer(raw, 'u1').reshape(climate.SHAPE)


def systems(atlas, ut, seed=DEFAULT_SEED):
    """Seed four births per half-day and inspect only the six most recent slots."""
    if not math.isfinite(ut):
        raise ValueError('Universal time must be finite')
    frame = np.zeros((75, 4), '<f4')
    epoch, fraction = divmod(ut, WINDOW)
    frame[0] = [*climate.season(ut/YEAR), fraction/WINDOW]
    for i in range(2):
        rng = Stream(seed, int(epoch)+i, 4)
        frame[1+i] = [rng.random(), rng.random(), rng.random(), (fraction-i*WINDOW)/RADIUS]

    slot = math.floor(ut/SLOT)
    index = 3
    for birth in range(slot-5, slot+1):
        for number, hemisphere in enumerate((-1, 1, -1, 1)):
            # An inactive sibling must never shift another event's random stream.
            rng = Stream(seed, birth, number)
            start = (birth+rng.random())*SLOT
            age = ut-start
            # Keep events within the six slots even for a late birth.
            life = rng.uniform(1.4, 2.5)*DAY
            if not 0 < age < life:
                continue
            phase = age/life
            lon = rng.uniform(-180, 180)
            lat = hemisphere*rng.uniform(31, 56)
            a, b, t = climate.season(start/YEAR)
            row, col = int((90-lat)/1.5), int((lon+180)/1.5)
            winds = atlas[1, :, row, col, 2:].astype(float)
            u, v = ((1-t)*winds[a]+t*winds[b]-128)*(40/127)
            speed = min(20, max(4, .62*u+3))
            gain = min(1, max(.22, (u+6)/19))
            drift = hemisphere*rng.uniform(.8, 4)+.35*v
            north = math.radians(lat)+drift*age/RADIUS
            east = math.radians(lon)+speed*age/(RADIUS*math.cos(.5*(math.radians(lat)+north)))
            s, c = math.sin(east), math.cos(east)
            y, h = math.sin(north), math.cos(north)
            tilt = rng.uniform(-.47, .47)
            tangent = np.array([-s, 0, c])
            pole = hemisphere*np.array([-c*y, h, -s*y])
            strength = math.sin(math.pi*phase)**2*gain*rng.uniform(.8, 1.48)
            radius = rng.uniform(670000, 1340000)*(.86+.34*phase)
            frame[index] = [c*h, y, s*h, RADIUS/radius]
            frame[index+1] = [*(math.cos(tilt)*tangent+math.sin(tilt)*pole), strength]
            winding = (.17+.96*rng.random())*(1.25+3.8*phase)
            frame[index+2] = [*(math.cos(tilt)*pole-math.sin(tilt)*tangent), winding]
            index += 3
    return frame


def probe(atlas, mode, count, payload, software=False):
    src = (wx.build.SOURCE/'asvc.hlsl').read_bytes()+b'\n'+Path(__file__).with_suffix('.hlsl').read_bytes()
    result = subprocess.run([wx.EXE, '120', str(len(src)), str(int(software)), '0', mode, str(count)],
                            input=src+b'\0'+wx.volume()+atlas.tobytes()+payload, capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors='replace'))
    return result


def generate(atlas, frames, software=False, profile=False, strips=False):
    """Return two RGBA8 conditions grids per time, plus optional GPU draw timings."""
    if not 1 <= len(frames) <= 64 or atlas.shape != climate.SHAPE or atlas.dtype != np.uint8:
        raise ValueError('Expected a complete atlas and 1 to 64 frames')
    params = np.asarray(frames, '<f4')
    if params.shape != (len(frames), 75, 4) or not np.isfinite(params).all():
        raise ValueError('Invalid system frames')
    mode = '--strips' if strips else '--profile' if profile else '--climate'
    result = probe(atlas, mode, len(frames), params.tobytes(), software)
    ms = [float(line.split()[3]) for line in result.stderr.splitlines()] if profile or strips else []
    return np.frombuffer(result.stdout, 'u1').reshape(len(frames), 2, 360, 720, 4), ms


def coverage(maps):
    return wx.overlap(*(maps[0, ..., k].astype('f')/255 for k in range(3)))


def encode(maps):
    """Bridge to the compact snapshot format for global and local visual tests."""
    weights = wx.AREA.reshape(360, 2).mean(axis=1)
    fields = maps.astype('f')
    fields[0, ..., 3] **= 2
    fields[1, ..., :2] **= 2
    weighted = fields*weights[None, :, None, None]
    base = weighted.reshape(2, 180, 2, 360, 2, 4).mean(axis=(2, 4))
    base /= weights.reshape(180, 2).mean(axis=1)[None, :, None, None]
    base[0, ..., 3] **= .5
    base[1, ..., :2] **= .5
    packed = wx.compact(np.rint(base).astype('u1').tobytes())
    band = wx.encode_band(coverage(maps), wx.expand(packed), 180)
    return packed, band


def preview(maps, dest, software=False):
    dest.mkdir(parents=True, exist_ok=True)
    packed, band = encode(maps)
    (dest/'conditions.bin').write_bytes(packed)
    (dest/'regional.bin').write_bytes(band)
    image = wx.render(wx.expand(packed), 180, software=software, band=band)
    for name, layer in zip(('cover', 'opacity', 'convection'), image.transpose(2, 0, 1)):
        wx.save_gray(dest/(name+'.png'), layer)
    wx.save_gray(dest/'globe.png', wx.globe(image[..., 1]))
    return wx.stats(image[..., 0])


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--compile', action='store_true')
    parser.add_argument('--warp', action='store_true', help='use the D3D11 software rasterizer')
    parser.add_argument('--days', default=250., type=float, help='Earth days from January 1')
    parser.add_argument('--seed', default=DEFAULT_SEED, type=int)
    args = parser.parse_args()
    if args.compile:
        wx.compile_probe()
    atlas = read_atlas()
    frame = systems(atlas, args.days*DAY, args.seed)
    grids, _ = generate(atlas, [frame], software=args.warp)
    stats = preview(grids[0], OUTPUT, args.warp)
    report = dict(days=args.days, seed=args.seed, stats=stats)
    print(json.dumps(report, indent=2))
    (OUTPUT/'preview.json').write_text(json.dumps(report, indent=2), encoding='utf8')
