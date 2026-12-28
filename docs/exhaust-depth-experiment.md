# Depth-aware exhaust experiment

The reference integrates the flight cloud volume to every exhaust fragment. It restores the trail against a background bank at 900 m and attenuates it when the camera is inside cloud. Its worst case exceeds the entire 16.67 ms frame budget several times over. Keep it as a visual reference. For a live prototype, start with one integral per particle and spend extra samples on large particles near cloud edges.

## GPU time

Measured on an RTX 2070 SUPER, Windows D3D11, 2560 × 1440, 60° vertical FOV, 32 steps, flight divisor 2, eight sunlight probes, steady ERA5 replay on Kerbin. Each cell is **added median GPU milliseconds for the exhaust draw** relative to the 512 m ordering rule. Each pair gives MSAA off / 8×. Cloud rendering, particles and history were active in all cases.

| Camera distance | Camera altitude | Per fragment | 4 × 4 per particle | Particle center |
|---:|---:|---:|---:|---:|
| 100 m | 3500 m | 0.29 / 0.31 | 0.02 / 0.03 | 0.02 / 0.02 |
| 300 m | 3500 m | 0.89 / 0.96 | 0.04 / 0.04 | 0.02 / 0.03 |
| 900 m | 3500 m | 5.50 / 6.05 | 0.25 / 0.25 | 0.10 / 0.10 |
| 3000 m | 3500 m | 1.41 / 1.78 | 0.38 / 0.37 | 0.15 / 0.15 |
| 300 m | 1050 m | 11.78 / 12.65 | 0.51 / 0.50 | 0.26 / 0.25 |
| 900 m | 1050 m | 73.10 / 81.36 | 3.38 / 3.36 | 1.37 / 1.36 |
| 3000 m | 1050 m | 7.73 / 9.77 | 2.14 / 2.14 | 0.86 / 0.85 |

At 900 m in dense cloud with 8× MSAA, total cloud and exhaust GPU time (median / p95) was 6.14 / 6.48 ms for the cutoff, 87.51 / 88.16 ms per fragment, 9.53 / 9.81 ms for 4 × 4 and 7.51 / 7.89 ms for center sampling. The center method leaves 8.78 ms at p95 for the rest of the frame at 60 FPS. These are renderer timings. The test excludes KSP simulation, Unity particle collection, sorting, uploads, final MSAA resolve and presentation.

Two runs used 60 trials per method per scene. The first had timing spikes early in the 8× series. The table uses the repeat with AA order reversed and image readback confined to warm-up. D3D11 timestamps bracket each draw and the combined renderer. The harness balances draw order over groups of four frames. Cold shader compilation and initial atlas setup are excluded.

## What the test draws

The fixture in tests/exhaust_acapello.npz records 1,744 stock particles from five Acapello engines during a single ascent. Each row holds camera-axis position relative to the vessel in metres, size, alpha and an additive flag. It includes 215 flame particles and 1,529 smoke particles. The harness reprojects these positions, rejects invisible quads, sorts back to front and draws analytic radial sprites. At 100 m only 236 particles remain in the frame. At 900 m there are 1,712, with many overlapping fragments. The short-range cost cannot be extrapolated from camera distance alone.

All paths use the same geometry, blend state and production cloud resources. For the baseline, the draw occurs before the final cloud composite beyond 512 m and after it for nearby vessels. For each depth-aware draw, let C be the premultiplied foreground cloud light and T its transmission up to the fragment. For particle color F and alpha a, output T F + a C with alpha a over the clouded scene. Additive fire uses zero alpha. This preserves light scattered in front of smoke. The reference clips the production volume march at the particle's forward depth. The other methods evaluate the same integral at the particle center or on a 4 × 4 grid covering each billboard, then interpolate in the latter case.

The three-column synthetic control uses identical angular profiles at 300 m, 6 km and 30 km with the baseline forced to foreground. The distant column dims behind the deck and survives through gaps. Center sampling misses some fine variation at the edge. The reference itself shows noise there because each fragment integrates separately without the normal temporal filter. The image comparisons use successive stationary frames, so the amplified differences include history variation. Inspect moving trails and large smoke quads in Unity before choosing a shipping method.

## Reproduce

Run build.py with the bundled replay, then run the following from the repository root with the normal build dependencies, NumPy and Pillow available.

```powershell
python tests/exhaust_depth.py --trials 60 --samples 8 1
```

Results under .build/runs/exhaust-depth include timing and summary CSV files, 1:1 crops, 50% comparisons and 8× amplified absolute RGB differences. Case 5 is the synthetic control. The benchmark instruments a copy of the shader and compiles its native hooks only in the test executable. No game installation or public plugin interface changes are required.
