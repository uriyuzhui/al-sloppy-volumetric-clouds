"""Match quality-checked NOAA ISD ceilings to the local reference snapshots."""
from datetime import datetime
import gzip
import json
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import urlopen

WORK = Path(__file__).resolve().parents[2] / '.build/weather'
BASE = 'https://www.ncei.noaa.gov/pub/data/noaa/'
STATIONS = {'747940-12868': 'Cape Kennedy', '747950-12867': 'Patrick'}


def nearest(records, target):
    best = None
    for row in records:
        if len(row) < 105 or row[75] not in '15':
            continue
        height = int(row[70:75])
        if not 0 <= height <= 22000:
            continue
        stamp = datetime.strptime(row[15:27], '%Y%m%d%H%M')
        minutes = int((stamp-target).total_seconds()//60)
        if abs(minutes) > 30 or (best and abs(minutes) >= abs(best['offset_minutes'])):
            continue
        best = dict(offset_minutes=minutes, unlimited=height == 22000,
                    ceiling_m_agl=None if height == 22000 else height,
                    latitude=int(row[28:34])/1000, longitude=int(row[34:41])/1000)
    return best


def main():
    matches = {}
    for snapshot in sorted((WORK/'input').glob('*.npz')):
        target = datetime.strptime(snapshot.stem, '%Y-%m-%dT%H')
        observations = {}
        for code, name in STATIONS.items():
            path = snapshot.parent / f'{code}-{target.year}.gz'
            if not path.exists():
                try:
                    with urlopen(f'{BASE}{target.year}/{path.name}', timeout=40) as response:
                        data = response.read(4_000_000)
                except HTTPError as error:
                    if error.code != 404:
                        raise
                    observations[name] = None
                    continue
                if len(data) >= 4_000_000 or not data.startswith(b'\x1f\x8b'):
                    raise ValueError('Unexpected ISD response')
                path.write_bytes(data)
            with gzip.open(path, 'rt', encoding='ascii', errors='replace') as f:
                observations[name] = nearest(f, target)
        matches[snapshot.stem] = observations
    if not matches:
        raise SystemExit('Fetch ERA5 snapshots first')
    print(json.dumps(matches, indent=2))
    (WORK/'ceilings.json').write_text(json.dumps(matches, indent=2), encoding='utf8')


if __name__ == '__main__':
    main()
