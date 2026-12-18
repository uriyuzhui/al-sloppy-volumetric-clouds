"""Offline weather format tests. Add --snapshots to check the full GPU comparison."""
from datetime import datetime
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools/weather'))
import evaluate as wx
import numpy as np
from stations import nearest

SNAPSHOTS = '--snapshots' in sys.argv
if SNAPSHOTS:
    sys.argv.remove('--snapshots')
LOCAL = '--local' in sys.argv
if LOCAL:
    sys.argv.remove('--local')
BENCH = '--bench' in sys.argv
if BENCH:
    sys.argv.remove('--bench')


class Weather(unittest.TestCase):
    def test_grid(self):
        nodes = np.broadcast_to(np.arange(1440.), (721, 1440))
        values = wx.centers(nodes)
        self.assertEqual(values[0, 0], 720.5)
        self.assertEqual(values[0, 719], 719.5)
        self.assertEqual(values[-1, 720], .5)
        with self.assertRaises(ValueError):
            wx.centers(nodes[:-1])
        fields = values*np.cos(np.radians(wx.LAT[:, None]))
        blocks = wx.shrink(fields, 180)
        self.assertAlmostEqual(wx.mean(fields), np.average(
            blocks.mean(axis=1), weights=wx.AREA.reshape(180, 4).mean(axis=1)))

    def test_interpolation(self):
        # Longitude wraps. The poles must never sample the opposite pole.
        values = np.array([[0., 0., 0., 4.], [8., 8., 8., 8.]])
        result = wx.upsample(values)
        self.assertEqual(result[0, 0], 1.)
        self.assertEqual(result[0, -1], 3.)
        self.assertEqual(result[-1, 0], 8.)

    def test_still_air(self):
        zeros = np.zeros((720, 1440), 'f')
        data = dict.fromkeys(('low','mid','high','liquid','ice','cape','u','v'), zeros)
        raw = wx.pack(data, 45)
        self.assertEqual(len(raw), 16*45**2)
        self.assertEqual(wx.expand(wx.compact(raw)), raw)
        self.assertEqual(raw[-4:], bytes([0, 0, 128, 128]))
        band = wx.regional_band(data, raw, 45)
        self.assertEqual(len(band), 4*45**2)
        self.assertEqual(wx.unpack_band(band), bytes([128])*(8*45**2))
        data['reference'] = np.ones_like(zeros)
        self.assertEqual(wx.pack(data, 45), raw)
        self.assertEqual(wx.regional_band(data, raw, 45), band)

    def test_codes(self):
        self.assertEqual(wx.unpack_band(bytes([0x07, 0xe7])), bytes([1, 128, 255, 128]))
        self.assertEqual(wx.compact(wx.expand(bytes(range(256)))), bytes(range(256)))

    def test_ceiling(self):
        def record(minutes, height, quality='1'):
            return (' '*15+f'2017090812{minutes:02d} +28500-080600'+' '*29+
                    f'{height:05d}'+quality+' '*30)
        time = datetime(2017, 9, 8, 12)
        invalid = [record(0, 99999), record(2, 1200, '3'), record(31, 1700)]
        self.assertIsNone(nearest(invalid, time))
        reports = invalid+[record(15, 800), record(10, 22000, '5')]
        self.assertTrue(nearest(reports, time)['unlimited'])
        self.assertIsNone(nearest(reports, time)['ceiling_m_agl'])
        self.assertEqual(nearest(reports+[record(5, 700)], time)['ceiling_m_agl'], 700)

    def test_placement_ignores_subgrid_phase(self):
        field = np.tile([0., 0., 1., 1.], (720, 360))
        other = 1-field
        for error in wx.placement(other, field).values():
            self.assertAlmostEqual(error, 0)
        self.assertGreater(wx.placement(field*.5, field)['mae_1deg'], .2)

    def test_local_basis(self):
        from local import camera, BENCH_VIEWS
        for view in BENCH_VIEWS.values():
            frame = camera(view, 1920)
            axes = frame[11:14, :3]
            np.testing.assert_allclose(axes @ axes.T, np.eye(3), atol=2e-7)
            np.testing.assert_allclose(axes[2], frame[0, :3]/np.linalg.norm(frame[0, :3]), atol=2e-7)
            np.testing.assert_array_equal(camera(view, 3840)[11:14], frame[11:14])

    @unittest.skipUnless(BENCH, 'requires local.py --bench')
    def test_cached_weather(self):
        from local import SNAPSHOT, BENCH_VIEWS
        path = wx.WORK/SNAPSHOT/'benchmark.json'
        reports = json.loads(path.read_text(encoding='utf8'))
        self.assertEqual(reports.keys(), BENCH_VIEWS.keys())
        for key, report in reports.items():
            with self.subTest(view=key):
                # Guard appearance and measurement validity. Speedups are device dependent.
                self.assertLess(report['alpha_mae'], .004)
                self.assertLess(report['rgb_mae'], .004)
                self.assertLess(report['rgb_p99'], .025)
                for mode in ('direct', 'cached'):
                    self.assertGreaterEqual(report[mode]['samples'], 5)
                    self.assertGreater(report[mode]['median_ms'], 0)

    @unittest.skipUnless(LOCAL, 'requires local.py')
    def test_flight_views(self):
        from local import SNAPSHOT, VIEWS
        folder = wx.WORK/SNAPSHOT/'local'
        views = json.loads((folder/'quality.json').read_text(encoding='utf8'))
        self.assertEqual(views.keys(), VIEWS.keys())
        for key, view in views.items():
            with self.subTest(view=key):
                for width in (1920, 3840):
                    with wx.Image.open(folder/f'{key}-{width}.png') as image:
                        self.assertEqual(image.size, (width, width*9//16))
                self.assertLess(view['alpha_mae'], .005)
                self.assertLess(view['rgb_mae'], .015)
                self.assertGreater(view['detail_correlation'], .92)
                self.assertGreater(view['rim_contrast'], view['interior_contrast'])
                self.assertGreater(view['interior_contrast'], .001)
        self.assertGreater(views['deck']['mean_opacity'], views['broken']['mean_opacity']+.3)
        self.assertGreater(views['growing']['rim_contrast'], views['deck']['rim_contrast'])

    @unittest.skipUnless(SNAPSHOTS, 'requires evaluate.py --compare-warp')
    def test_gpu_snapshots(self):
        from fetch import DATES
        reports = json.loads((wx.WORK/'summary.json').read_text(encoding='utf8'))
        by_date = {r['utc']: r for r in reports}
        for stamp in DATES:
            with self.subTest(stamp=stamp):
                report = by_date[stamp]
                cases = report['cases']
                old, base, new = (cases[k] for k in ('original', '180_compact', 'regional'))
                self.assertEqual(new['bytes'], 388800)
                self.assertLess(new['zlib_bytes'], cases['180']['zlib_bytes'])
                self.assertLess(abs(base['mae']-cases['180']['mae']), .005)
                self.assertLess(base['opacity_mae_vs_8bit'], .03)
                for k in ('mae_1deg', 'mae_5deg', 'partial_1deg'):
                    self.assertLess(new['placement'][k],
                                    min(old['placement'][k], base['placement'][k]), k)
                self.assertLess(abs(new['stats']['cover']-report['reference']['cover']), .02)
                for case in cases.values():
                    self.assertLess(case['warp_mean_difference'], .005)


if __name__ == '__main__':
    unittest.main()
