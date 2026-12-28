# Depth-aware exhaust experiment

## Stock flight prototype

Both planets use the same shader set. Set `depthAwareExhaust` to 1 in the active planet section and apply to sample the cloud integral at each supported stock exhaust billboard. Kerbin defaults to 1. Setting it to 0 restores the legacy 512 m ordering. Earth defaults to 0 and keeps its after-alpha sky and flare ordering even when enabled.

This path requires a local forward flight camera, the default render stage and no diagnostics. Kerbin retains the compatibility exclusions for Scatterer, EVE, Kopernicus, Waterfall and SmokeScreen. On Earth the opt-in applies only to recognized stock materials. Other effects, including Waterfall plumes, retain their original handling.

The active vessel supplies camera-facing stock `fx_exhaust*` additive and `fx_smokeTrail*` alpha-blended particles. KSP keeps simulating them. Before culling, ASVC transforms the centers into camera space, filters and sorts the billboards, and submits the particles and stock textures with the camera event ID. Once accepted, ASVC hides just those renderers until the camera finishes. The native pass reuses the flight march on a compact 64-wide target and depth-tests the textured quads against the camera depth buffer. Other effects stay with Unity.

The 4,096-particle limit, unsupported textures or simulation spaces, and cameras above the local volume range (40 km at stock scale) retain the legacy path. Each blend type supports one texture per frame. This is a limited material reproduction. Soft intersections, fog and variation across a large billboard can differ from Unity. Center sampling can pop where a particle crosses a sharp cloud edge. The 4 × 4 and per-fragment methods remain references.

Run `python tests/exhaust_depth.py --stock --samples 1 8 --trials 60` to measure the native submission path with generated radial textures. Compare the total GPU times in `stock-timing-*.csv`. In `stock-*.png`, the upper row uses legacy sorting and the lower row uses the production pass. Columns show a background bank, dense cloud and a three-distance control. The test excludes Unity simulation, extraction, sorting and presentation.

At 900 m on the same RTX 2070 SUPER, 60 paired trials at 1440p measured these median changes in total GPU time. The initial run and the repeat with the checked-in harness are shown separately. Absolute GPU times vary with load.

| Scene | Initial off / 8× (ms) | Repeat off / 8× (ms) |
|---|---:|---:|
| Above bank | +0.23 / +0.20 | +0.38 / +0.40 |
| Dense cloud | +1.09 / +0.96 | +1.05 / +0.94 |

The isolated Acapello flight used KSP's camera at 1280 × 720 with the simulation frozen for paired captures at 300 and 900 m. The sequence was off, 8×, 2×, 4×, then off. At 900 m the median of five paired differences in mean frame time was +1.81 ms (40 frames per setting). This includes Unity work and frame pacing. It cannot be added to the GPU numbers. Smoke looked brighter at 900 m over water, and the angle check kept the trail in front of a background cloud. This flight did not measure a full ascent through a foreground bank.

## Original sampling comparison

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

The three-column synthetic control uses identical angular profiles at 300 m, 6 km and 30 km with the baseline forced to foreground. The distant column dims behind the deck and survives through gaps. Center sampling misses some fine variation at the edge. The reference itself shows noise there because each fragment integrates separately without the normal temporal filter. The image comparisons use successive stationary frames, so the amplified differences include history variation. Inspect moving trails and large smoke quads in Unity before shipping.

## Reproduce

Run build.py with the bundled replay, then run the following from the repository root with the normal build dependencies, NumPy and Pillow available.

```powershell
python tests/exhaust_depth.py --trials 60 --samples 8 1
```

Results under .build/runs/exhaust-depth include timing and summary CSV files, 1:1 crops, 50% comparisons and 8× amplified absolute RGB differences. Case 5 is the synthetic control. The benchmark appends reference shaders to a copy of the flight source and compiles its timing hooks only in the test executable. No game installation is required.
