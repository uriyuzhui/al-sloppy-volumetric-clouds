"""Build a compact Earth seasonal atlas from WeatherBench 2 daily climatology."""
import argparse
import hashlib
import json

from fetch import CACHE, get
import numpy as np
from numcodecs import Blosc

BASE = ('https://storage.googleapis.com/weatherbench2/datasets/era5-daily-climatology/'
        '1990-2017-daily_clim_daily_mean_61_dw_240x121_equiangular_with_poles_conservative.zarr/')
WORK = CACHE.parent/'climate'
ATLAS = WORK/'earth.bin'
SHAPE = (2, 12, 120, 240, 4)
# Day-of-year climatology includes day 366. Keep every day once.
EDGES = np.cumsum([0, 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31])
CENTRES = (EDGES[1:]+EDGES[:-1])*.5
# Texture A holds fractional cover, vapour, precipitation and boundary height.
# Texture B holds U/V at 10 m and 500 hPa. Wind code 128 is exactly calm.
FIELDS = [
    ('total_cloud_cover', '(0 - 1)', 1),
    ('total_column_water_vapour', 'kg m**-2', 70),
    ('total_precipitation_24hr', 'm', .030),
    ('boundary_layer_height', 'm', 2000),
    ('10m_u_component_of_wind', 'm s**-1', 16),
    ('10m_v_component_of_wind', 'm s**-1', 16),
    ('u_component_of_wind', 'm s**-1', 40),
    ('v_component_of_wind', 'm s**-1', 40),
]


def season(years):
    """Adjacent month centres and linear weight, including December to January."""
    day = (years % 1)*366
    right = int(np.searchsorted(CENTRES, day, side='right'))
    start = CENTRES[right-1] - (366 if right == 0 else 0)
    end = CENTRES[right % 12] + (366 if right == 12 else 0)
    return (right-1) % 12, right % 12, (day-start)/(end-start)


def monthly(daily):
    """Average by month, then sample cell centres from eastward, south-first nodes."""
    if daily.shape != (366, 240, 121) or not np.isfinite(daily).all():
        raise ValueError('Expected complete WeatherBench daily grids')
    means = np.stack([daily[a:b].mean(axis=0, dtype='d') for a, b in zip(EDGES, EDGES[1:])])
    nodes = np.roll(means.transpose(0, 2, 1)[:, ::-1], 120, axis=2)
    pair = nodes[:, 1:]+nodes[:, :-1]
    return (pair+np.roll(pair, -1, axis=2))*.25


def build(download=False):
    cache = WORK/'input'
    hashes = {}

    def read(path):
        if not download and not (cache/path).exists():
            raise FileNotFoundError(f'Missing {path}. Run climate.py --fetch first')
        buf = get(path, cache=cache, base=BASE, limit=22_000_000)
        hashes[path] = hashlib.sha256(buf).hexdigest()
        return buf

    meta = json.loads(read('.zmetadata'))['metadata']

    def chunk(key, index, shape, dtype, axes):
        layout = meta[key+'/.zarray']
        if (layout['chunks'] != list(shape) or layout['dtype'] != dtype or layout['order'] != 'C'
                or layout['filters'] or layout['compressor']['id'] != 'blosc'
                or meta[key+'/.zattrs']['_ARRAY_DIMENSIONS'] != axes):
            raise ValueError(f'Unexpected grid layout for {key}')
        buf = read(key+'/'+index)
        if (int.from_bytes(buf[4:8], 'little') != np.prod(shape)*np.dtype(dtype).itemsize
                or int.from_bytes(buf[12:16], 'little') != len(buf)):
            raise ValueError(f'Invalid compressed chunk for {key}')
        return np.frombuffer(Blosc().decode(buf), dtype).reshape(shape)

    for name, axis in [('latitude', np.arange(121)*1.5-90), ('longitude', np.arange(240)*1.5),
                       ('dayofyear', np.arange(1, 367, dtype='<i8')), ('level', np.array(
                           [50, 100, 150, 200, 250, 300, 400, 500, 600, 700, 850, 925, 1000], '<i8'))]:
        if not np.allclose(chunk(name, '0', axis.shape, axis.dtype.str, [name]), axis, rtol=0, atol=1e-8):
            raise ValueError(f'Unexpected {name} axis')

    atlas = np.empty(SHAPE, 'u1')
    report = {}
    for i, (name, units, scale) in enumerate(FIELDS):
        if meta[name+'/.zattrs']['units'] != units:
            raise ValueError(f'Unexpected units for {name}')
        upper = i >= 6
        axes = ['dayofyear']+(['level'] if upper else [])+['longitude', 'latitude']
        shape = (183, 1, 240, 121) if upper else (183, 240, 121)
        values = np.empty((366, 240, 121), 'f')
        for j in range(2):
            index = f'{j}.7.0.0' if upper else f'{j}.0.0'
            values[j*183:(j+1)*183] = chunk(name, index, shape, '<f4', axes).squeeze()
        means = monthly(values)
        if i < 4:
            for row in (0, -1):
                means[:, row] = means[:, row].mean(axis=1, keepdims=True)
        gain, bias = (255, 0) if i < 4 else (127, 128)
        codes = np.clip(np.rint(means*gain/scale+bias), 0, 255)
        atlas[i//4, ..., i % 4] = codes
        report[name] = dict(units=units, minimum=float(means.min()), maximum=float(means.max()),
                            mae=float(abs(means-(codes-bias)*scale/gain).mean()))
        print(name, report[name], flush=True)

    raw = atlas.tobytes()
    ATLAS.write_bytes(raw)
    manifest = dict(source=BASE, chunks=hashes, fields=report, bytes=len(raw),
                    sha256=hashlib.sha256(raw).hexdigest())
    ATLAS.with_suffix('.json').write_text(json.dumps(manifest, indent=2), encoding='utf8')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--fetch', action='store_true', help='download missing inputs from WeatherBench 2')
    build(parser.parse_args().fetch)
