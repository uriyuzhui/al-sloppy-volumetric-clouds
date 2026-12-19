"""Download only selected public ERA5 surface fields to the ignored work area."""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta
import hashlib
import json
from pathlib import Path
import sys
import time
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / '.build/deps'))
import numpy as np
from numcodecs import Blosc

CACHE = ROOT / '.build/weather/input'
BASE = 'https://storage.googleapis.com/gcp-public-data-arco-era5/ar/full_37-1h-0p25deg-chunk-1.zarr-v3/'
FIELDS = dict(low='low_cloud_cover', mid='medium_cloud_cover', high='high_cloud_cover',
              liquid='total_column_cloud_liquid_water', ice='total_column_cloud_ice_water',
              cape='convective_available_potential_energy', u='10m_u_component_of_wind',
              v='10m_v_component_of_wind', reference='total_cloud_cover')
DATES = ['1951-01-05T21', '2017-09-08T12', '2022-12-07T09', '2022-12-07T15',
         '1985-04-15T00', '2012-07-15T06']


def get(path, *, cache=CACHE, base=BASE, limit=8_000_000):
    dest = cache / path
    if dest.exists():
        return dest.read_bytes()
    dest.parent.mkdir(parents=True, exist_ok=True)
    for i in range(3):
        try:
            with urlopen(base + path, timeout=90) as response:
                data = response.read(limit+1)
                if response.headers.get('Content-Length') and len(data) != int(response.headers['Content-Length']):
                    raise OSError(f'Truncated response for {path}')
            if not data or len(data) > limit:
                raise ValueError(f'Unexpected response size for {path}')
            tmp = dest.with_suffix('.part')
            tmp.write_bytes(data)
            tmp.replace(dest)
            return data
        except OSError:
            if i == 2:
                raise
            time.sleep(2**i)


def read(meta, variable, chunk, shape):
    info = meta[variable + '/.zarray']
    if (info['chunks'] != list(shape) or info['order'] != 'C' or info['dtype'] != '<f4'
            or info['filters'] or info['compressor']['id'] != 'blosc'):
        raise ValueError(f'Unsupported layout for {variable}')
    data = get(variable + '/' + chunk)
    if int.from_bytes(data[4:8], 'little') != 4 * np.prod(shape):
        raise ValueError(f'Invalid chunk size for {variable}')
    values = np.frombuffer(Blosc().decode(data), '<f4').reshape(shape)
    if not np.isfinite(values).all():
        raise ValueError(f'Missing data for {variable}')
    return values


def main():
    meta = json.loads(get('.zmetadata'))['metadata']
    if meta['time/.zattrs']['units'] != 'hours since 1900-01-01 00:00:00':
        raise ValueError('Unexpected time axis')
    lat = read(meta, 'latitude', '0', (721,))
    lon = read(meta, 'longitude', '0', (1440,))
    if not (np.array_equal(lat, 90 - .25*np.arange(721)) and np.array_equal(lon, .25*np.arange(1440))):
        raise ValueError('Unexpected grid')
    for stamp in sys.argv[1:] or DATES:
        date = datetime.strptime(stamp, '%Y-%m-%dT%H')
        if not meta['.zattrs']['valid_time_start'] <= stamp[:10] <= meta['.zattrs']['valid_time_stop']:
            raise ValueError('Outside the finalized ERA5 period')
        hour = (date - datetime(1900, 1, 1)) // timedelta(hours=1)

        def extract(variable):
            if meta[variable + '/.zattrs']['_ARRAY_DIMENSIONS'] != ['time', 'latitude', 'longitude']:
                raise ValueError(f'Unexpected axes for {variable}')
            return read(meta, variable, f'{hour}.0.0', (1, 721, 1440))[0]

        with ThreadPoolExecutor(max_workers=3) as workers:
            arrays = dict(zip(FIELDS, workers.map(extract, FIELDS.values())))
        np.savez(CACHE / stamp, **arrays)
        digest = {k: hashlib.sha256(v.tobytes()).hexdigest() for k, v in arrays.items()}
        (CACHE / (stamp + '.json')).write_text(json.dumps(digest, indent=2), encoding='ascii')
        print(stamp, 'UTC', {k: round(float(x.mean()), 4) for k, x in arrays.items()}, flush=True)


if __name__ == '__main__':
    main()
