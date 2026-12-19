"""Offline checks for the Earth atlas and the seekable GPU weather generator."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'tools/weather'))
import climate
import synoptic as syn
import spectrum
import numpy as np

GPU = '--gpu' in sys.argv
if GPU:
    sys.argv.remove('--gpu')
LOCAL = '--local' in sys.argv
if LOCAL:
    sys.argv.remove('--local')


class Climate(unittest.TestCase):
    def test_orientation_and_months(self):
        x = np.arange(240)[None, :, None]
        y = np.arange(121)[None, None, :]
        day = np.arange(366)[:, None, None]
        a = climate.monthly((x+1000*y+day).astype('f'))
        self.assertEqual(a.shape, (12, 120, 240))
        self.assertEqual(a[0, 0, 0], 120.5+119500+15)
        self.assertEqual(a[1, -1, 119], 119.5+500+45)
        self.assertEqual(a[-1, -1, 120], .5+500+350)

    def test_year_boundary(self):
        for year in (-100, 0, 1, 1000):
            a, b, t = climate.season(year)
            self.assertEqual((a, b), (11, 0))
            self.assertAlmostEqual(t, .5)
        for month, centre in enumerate(climate.CENTRES):
            a, b, t = climate.season(centre/366)
            self.assertEqual(a if t < .5 else b, month)
            self.assertAlmostEqual(min(t, 1-t), 0.)

    def test_seek(self):
        atlas = np.full(climate.SHAPE, 128, 'u1')
        a = syn.systems(atlas, -17.)
        future = syn.systems(atlas, syn.YEAR*10000)
        self.assertEqual(future.nbytes, 1200)
        np.testing.assert_array_equal(a, syn.systems(atlas, -17.))
        self.assertFalse(np.array_equal(a, syn.systems(atlas, -17., seed=11)))
        for frame in (a, future):
            storms = frame[3:].reshape(-1, 3, 4)
            active = storms[storms[:, 1, 3] > 0]
            self.assertTrue(0 < len(active) <= 24)
            for basis in active[..., :3]:
                np.testing.assert_allclose(basis @ basis.T, np.eye(3), atol=2e-7)
        with self.assertRaises(ValueError):
            syn.systems(atlas, float('nan'))

    def test_storm_continuity(self):
        atlas = np.full(climate.SHAPE, 128, 'u1')
        previous = None
        for t in range(-syn.SLOT, syn.DAY, 600):
            frame = syn.systems(atlas, t)
            storms = frame[3:].reshape(-1, 3, 4)
            if previous is not None:
                for storm in storms[storms[:, 1, 3] > .01]:
                    distance = np.linalg.norm(previous[:, 0, :3]-storm[0, :3], axis=1)
                    self.assertLess(distance.min(), .003)
            previous = storms

    def test_window_handoff(self):
        atlas = np.full(climate.SHAPE, 128, 'u1')
        for t in (0, syn.WINDOW, -syn.WINDOW):
            before = syn.systems(atlas, t-.1)
            after = syn.systems(atlas, t)
            np.testing.assert_array_equal(before[2, :3], after[1, :3])
            self.assertGreater(before[0, 3], .999)
            self.assertEqual(after[0, 3], 0)

    def test_constant_bridge(self):
        maps = np.zeros((2, 360, 720, 4), 'u1')
        maps[0, ..., 0] = 255
        maps[1, ..., 2:] = 128
        data, correction = syn.encode(maps)
        self.assertEqual(len(data)+len(correction), 388800)
        self.assertEqual(correction, b'\x77'*129600)
        self.assertEqual(syn.wx.expand(data), maps[:, ::2, ::2].tobytes())

    def test_spectrum(self):
        # Eight cycles per 24 degrees give a three-degree pattern.
        phase = np.arange(720)*np.pi/3
        field = np.broadcast_to(.5+.25*np.sin(phase), (360, 720))
        power, peak = spectrum.power(field)
        bands = spectrum.bands(power)
        self.assertEqual(max(bands, key=bands.get), '2_4deg')
        self.assertAlmostEqual(bands['2_4deg'], .25/np.sqrt(2), places=4)
        self.assertGreater(peak, .95)
        _, flat = spectrum.power(np.ones_like(field))
        self.assertEqual(flat, 0)

    def test_point_sampling(self):
        import calibrate
        field = np.arange(721*1440).reshape(721, 1440)
        grid = calibrate.sample_centres(field)
        self.assertEqual(grid.shape, (360, 720))
        np.testing.assert_array_equal(grid[0, [0, 359, 360, 719]], field[1, [721, 1439, 1, 719]])
        self.assertEqual(grid[-1, 0], field[719, 721])

    def test_fft_likelihood(self):
        obs = np.ones((4, spectrum.SIZE, spectrum.SIZE))
        model = obs.copy()
        model[:, 0, 0] = 0
        model[:, spectrum.RADIUS >= 1] = 0
        self.assertEqual(spectrum.similarity(obs, model)['similarity'], 1.)
        # Halving power in one band of one layer gives 1/16 of the full loss.
        annulus = (spectrum.RADIUS >= .125) & (spectrum.RADIUS < .25)
        model[1, annulus] *= .5
        score = spectrum.similarity(obs, model)
        self.assertAlmostEqual(score['loss'], (1-np.log(2))/16)
        self.assertAlmostEqual(score['similarity'], np.exp(-score['loss']))
        self.assertEqual(score['layers']['total']['similarity'], 1.)
        model[1, 1, 1] = np.nan
        with self.assertRaises(ValueError):
            spectrum.similarity(obs, model)

    def test_sixfold(self):
        theta = np.arctan2(spectrum.FREQ[:, None], spectrum.FREQ)
        for phase in (0, .7, 2.):
            spokes = 10**(.1*np.cos(6*theta+phase))
            self.assertGreater(spectrum.sixfold_db(spokes), .9)
        # A broad directional preference is not a six-spoke pattern.
        self.assertLess(spectrum.sixfold_db(10**(.1*np.cos(2*theta))), .05)

    def test_edge_orientation(self):
        y, x = np.indices((360, 720))
        horizontal = np.sin(y*.3)
        vertical = np.sin(x*np.pi/18)
        for field, expected in ((horizontal, 1), (vertical, -1)):
            coherence, zonal, _ = spectrum.orientation(field, north=False)
            self.assertAlmostEqual(coherence, 1, places=5)
            self.assertAlmostEqual(zonal, expected, places=5)
        flat = spectrum.orientation(np.zeros_like(x), north=True)
        np.testing.assert_array_equal(flat[2], 0)
        field = np.where(y < 180, horizontal, vertical)
        self.assertGreater(spectrum.orientation(field, north=True)[1], .99)
        self.assertLess(spectrum.orientation(field, north=False)[1], -.99)

    def test_orientation_lags(self):
        field = np.random.default_rng(41).random((360, 720))
        _, _, a = spectrum.orientation(field, north=False)
        _, _, b = spectrum.orientation(np.roll(field, 217, axis=1), north=False)
        self.assertEqual(a.shape, (41, 41))
        self.assertAlmostEqual(a[20, 20], 1.)
        np.testing.assert_allclose(a, a[::-1, ::-1], atol=1e-6)
        np.testing.assert_allclose(a, b, atol=1e-6)

    def test_flow_seasons(self):
        import calibrate
        rows = [dict(layer=(month, 0, None)) for month in range(12)]*2
        result = calibrate.seasonal_flow(rows)
        self.assertEqual([result[s]['layer']['coherence'] for s in ('DJF','MAM','JJA','SON')],
                         [4, 3, 6, 9])

    def test_tropical_runs(self):
        field = np.zeros((360, 720), 'f')
        field[:, :6] = field[:, -6:] = 1
        metrics, _ = spectrum.tropics(field, field, field, field)
        self.assertAlmostEqual(metrics['run_deg'], 6.)
        self.assertAlmostEqual(metrics['all_three'], 12/720)

    @unittest.skipUnless(GPU, 'requires climate.py, fetch.py and the compiled probe')
    def test_atlas_and_gpu(self):
        import calibrate
        atlas = syn.read_atlas()
        meta = json.loads(climate.ATLAS.with_suffix('.json').read_text())
        self.assertEqual(hashlib.sha256(atlas).hexdigest(), meta['sha256'])
        self.assertLess(atlas.nbytes, 3*1024**2)
        self.assertLess(meta['fields']['total_cloud_cover']['mae'], .002)
        np.testing.assert_array_equal(np.ptp(atlas[0, :, (0, -1)], axis=-2), 0)
        results = calibrate.temporal(atlas)
        self.assertTrue(results['repeat_exact'])
        self.assertTrue(results['strips_exact'])
        self.assertLess(results['warp_mae'], .005)
        self.assertLess(results['max_boundary_change_2s'], .001)
        self.assertLess(results['change_1min'], .01)
        self.assertTrue(.02 < results['change_1h'] < results['change_6h'] < .3)
        self.assertGreater(results['change_1year'], .1)

    @unittest.skipUnless(GPU, 'requires the Earth atlas and compiled native probe')
    def test_native_timeline(self):
        atlas = syn.read_atlas()
        seed = syn.DEFAULT_SEED

        def run(requests):
            payload = b''.join(struct.pack('<dQQ', *r) for r in requests)
            proc = syn.probe(atlas, '--timeline', len(requests), payload)
            steps = np.array([line.split() for line in proc.stderr.splitlines()], float)
            self.assertEqual(steps.shape, (len(requests), 7))
            # Mirror only the completed texture contents, independently of
            # the native scheduling policy. No partial or stale reads allowed.
            slots = {}
            for (ut, key, version), (write, strip, first, second, blend, reset, us) in zip(requests, steps):
                tick = int(ut//60)
                if write == 3:
                    slots[3] = (tick, key, version, 4)
                elif write >= 0:
                    dest = tick+(int(write)-tick)%3
                    if strip:
                        self.assertEqual(slots[write], (dest, key, version, strip))
                    slots[write] = (dest, key, version, strip+1)
                self.assertEqual(slots[first], (tick, key, version, 4))
                self.assertEqual(slots[second], (tick+int(second != first), key, version, 4))
                self.assertAlmostEqual(blend, ut/60-tick if second != first else 0, places=6)
            height = 90 if steps[-1, 2] == 3 else 360
            pair = np.frombuffer(proc.stdout, 'u1').reshape(2, 2, height, height*2, 4)
            return steps, pair

        start = 250*syn.DAY+17
        distant = -1000*syn.YEAR+32
        # Interrupt the current write, return to it, then invalidate by seed
        # and resource revision before allowing both bracketing maps to finish.
        req = [(start, seed, 0)]*3+[(distant, seed, 0)]+[(start, seed, 0)]*13
        steps, resumed = run(req)
        self.assertEqual(steps[5, 1], 2)
        t = start//60*60
        expected, _ = syn.generate(atlas, [syn.systems(atlas, t+i*60) for i in range(2)])
        np.testing.assert_array_equal(resumed, expected)
        req += [(start, seed+1, 0)]*2+[(start, seed+1, 1)]*3
        req += [(distant+i*7200, seed, 2) for i in range(20)]
        req += [(distant, seed, 2)]*14
        steps, pair = run(req)
        self.assertTrue(np.all(steps[[0,3,4,17,19], 5] == 1))
        self.assertEqual(steps[-14, 0], 3)
        self.assertEqual(steps[-1, 0], -1)
        self.assertNotEqual(steps[-1, 2], steps[-1, 3])
        t = distant//60*60
        expected, _ = syn.generate(atlas, [syn.systems(atlas, t+i*60) for i in range(2)])
        np.testing.assert_array_equal(pair, expected)
        steps, preview = run([(start, seed, 0)])
        self.assertEqual(preview.shape[2], 90)
        np.testing.assert_array_equal(preview[0], preview[1])
        self.assertGreater(np.std(preview[0, 0, ..., 0]), 10)

    @unittest.skipUnless(GPU, 'requires calibrate.py')
    def test_ensemble(self):
        report = json.loads((climate.WORK/'calibration.json').read_text())
        synth = report['synthetic']
        self.assertEqual(synth['count'], 144)
        self.assertLess(synth['annual_mae'], .05)
        self.assertLess(abs(synth['stats']['cover']-synth['target_cover']), .02)
        self.assertLess(abs(synth['seam_ratio']-1), .15)
        for key, val in report['era5']['stats'].items():
            self.assertLess(abs(synth['stats'][key]-val), .04, key)
        for site, val in synth['target_sites'].items():
            self.assertLess(abs(synth['sites'][site]-val), .1, site)

        # Global cover can match while tropical plumes fragment or all
        # three layers fill the same gaps. Test them separately.
        obs, model = report['era5']['tropics'], synth['tropics']
        for key in ('low', 'mid', 'high', 'all_three', 'high_without_mid'):
            self.assertLess(abs(obs[key]-model[key]), .055, key)
        self.assertLess(abs(obs['run_deg']-model['run_deg']), 1.)
        self.assertLess(abs(obs['high_run_deg']-model['high_run_deg']), 1.5)
        # Check both hemispheres. Long straight stripes can raise coherence
        # while disagreeing with the reference at oblique lags.
        for belt in ('south_total', 'south_low', 'north_total', 'north_low'):
            flow = report['flow'][belt]
            self.assertLess(flow['rmse'], .06, belt)
            for key in ('coherence', 'zonal_bias', 'east_4deg', 'east_8deg'):
                self.assertLess(abs(flow['synthetic'][key]-flow['era5'][key]), .085, (belt, key))
            for season in synth['seasonal_flow'].values():
                self.assertTrue(.4 < season[belt]['coherence'] < .65, belt)
        fft = report['fft']
        self.assertGreater(fft['similarity'], .95)
        self.assertLess(fft['layers']['low']['synthetic_sixfold_db'], .4)
        self.assertLess(model['low_sixfold_db'], obs['low_sixfold_db']+.15)
        for layer in spectrum.LAYERS:
            self.assertGreater(fft['layers'][layer]['similarity'], .93, layer)
            key = layer+'_repeat_p90'
            self.assertLess(model[key], obs[key]+.05, key)
            for band, rms in report['era5']['spectrum_rms'][layer].items():
                ratio = synth['spectrum_rms'][layer][band]/rms
                self.assertTrue(.65 < ratio < 1.35, (layer, band, ratio))

    @unittest.skipUnless(LOCAL, 'requires the default synoptic.py preview and local.py --synthetic')
    def test_flight(self):
        import local
        views = json.loads((syn.OUTPUT/'local/quality.json').read_text())
        self.assertEqual(views.keys(), local.SYNTHETIC_VIEWS.keys())
        for key, metrics in views.items():
            self.assertNotIn('skipped', metrics, key)
            self.assertGreater(metrics['detail_correlation'], .92, key)
            self.assertLess(metrics['rgb_mae'], .015, key)
            self.assertGreater(metrics['rim_contrast'], metrics['interior_contrast'], key)


if __name__ == '__main__':
    unittest.main()
