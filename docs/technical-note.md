# ASVC technical note

## Build and install from source

The source-only archive (`asvc-source.zip`) requires a build to compile the plugins and generate the 3D noise texture. Use 64-bit Python and the .NET Framework 4.x C# compiler on Windows. Close KSP and replace the example path with your game folder.

```powershell
python -m pip install -r requirements.txt
python build.py --ksp "C:\Kerbal Space Program" --install
```

For a manual install, omit `--install` and merge **`dist/GameData`** into your KSP folder after the build finishes.

## How the weather works

The standard release generates clouds procedurally on both worlds. ASVC's [texture generator](../tools/bake.py) builds a 128 × 128 × 128 noise volume from a numeric seed. The [shader](../GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl) uses it to add fine detail to larger cloud formations.

An **experimental RSS Earth preview** explores how much real-world geography and seasonality can fit in a small weather model. We use [ERA5 reanalysis](https://doi.org/10.24381/cds.adbb2d47) to compare generated cloud patterns with historical estimates. The preview combines a **2.64 MiB seasonal atlas** with a seed and game time to generate plausible weather offline. It can produce skies for dates outside the reference period, but it cannot tell you exactly what the sky looked like on a particular launch day.

See the [weather experiments and measurements](../tools/weather/README.md) for the comparison of 144 generated maps with six ERA5 snapshots.

## What works today

The offline probes isolate placement, local appearance and performance. A separate renderer test submits camera frames to the same native callback as KSP.

| Phase | Status | Question |
| --- | --- | --- |
| A. Reconstruction | Offline baseline | How much structure survives compression of an individual weather snapshot? |
| B. Flight rendering | Offline baseline | Can compact conditions drive detailed local clouds and their shadows? |
| C. Climate and moving systems | Earth prototype | Can seasonal geography and a seed generate plausible maps at arbitrary times? |
| D. Runtime scheduling | Connected to D3D11 | Can KSP maintain complete, interpolated maps through warp, reloads and camera changes? |
| E. Renderer integration | RSS preview under test | Do orbital, flight and shadow passes agree at every handoff? |

The six initial reconstruction snapshots average 234 KiB each after compression. The synthetic generator needs only a 2.64 MiB seasonal atlas, the existing noise volume, a seed and time. It can generate dates outside the reference period. Both approaches keep local detail independent of the resolution of the source observations.

The encoder receives low, middle and high cloud fractions from reanalysis. It withholds total cloud fraction for scoring. Both come from the same model, so a low error measures reconstruction fidelity. It cannot establish forecast skill or demonstrate that a synthetic generator produces realistic weather.

The encoder produces two RGBA8 maps. The first stores low, middle and high fractional cover plus column liquid. The second stores column ice, convective potential and east/north surface wind. The surface wind is only a proxy for organizing low clouds. Upper air needs its own motion before implementing realistic shear. Use independent diagnostics for area covered, optical thickness and apparent brightness. Avoid fitting photographed white pixels as cloud fraction.

## Spatial scales

The [offline probe and results](../tools/weather/README.md) use three scales. In the first prototype, multiplying periodic noise by coverage times its complement placed the most noise in partly cloudy regions. The one-degree grid had already lost many directional structures there. Repeating the same detail in opacity made it more visible.

1. **Broad cover.** Reconstruct three layers and five conditioning fields from two 360 by 180 textures. Estimate combined cover between the maximum and random overlap limits.
2. **Regional structure.** Encode how much the estimated cover at half-degree spacing differs from the filtered base. Apply modest edge pre-emphasis before packing this difference. Decode to a single 720 by 360 R8 texture with a neutral value of 128. Add the signed correction before procedural detail. This costs one extra bilinear fetch and about 253 KiB of GPU storage per active snapshot. The correction belongs to its particular encoded base and must update together with it.
3. **Fine texture.** Bend the sampling coordinates on the sphere, average along the wind and blend a rotated second sample. Use restrained contrast on sheets. Avoid applying the same strong texture again in opacity. This is procedural detail with a limited amplitude, not a mathematically isolated high-pass signal.

The reconstruction benchmark uses higher-resolution layer inputs to supply the regional band. The synthetic experiment generates half-degree conditions directly and derives both the base and regional correction from them for comparison. A correction to combined cover alone cannot assign altitude. The runtime retains the generated layers on the GPU and skips the intermediate file encoding.

## What the weather map can constrain

Use regional forecasts and reanalysis to place weather and choose its character. A coverage fraction is an area average. A partly cloudy region can contain both opaque billows and clear air. Feeding that fraction directly into local opacity produces haze and loses the distinction. The numerical inputs here are grids, so the limiting factor is their spatial support even before any screenshot compression.

| Scale | Control from weather | Freedom for synthesis | How to check |
| --- | --- | --- | --- |
| Global | Seasonal geography, system positions, broad clear and cloudy sectors | Subgrid arrangement | Area-weighted 5° placement, global coverage |
| Regional | Layer occupancy, instability, water, wind and regional coverage | Orientation, connectivity, individual cell placement, open gaps | 1° placement including partly cloudy areas, visual inspection of fronts and wakes |
| Flight | Continuous local regime, moisture supply, base and upper-layer potential | Silhouette, erosion, rolls, optical thickness, light and shadow | Native-resolution views, oblique and straight down, rim and interior contrast, stability across resolution and motion |

The first two checks apply to paired reconstruction experiments. Free-running synthetic weather needs statistical comparisons across many places and dates. Pixel agreement with one historic storm is inappropriate in that case.

The offline flight adapter uses a moving-air proxy from surface wind to orient clusters. The same body-fixed procedural fields supply both camera and sunlight samples. It apportions the combined regional correction by layer occupancy as a provisional heuristic. It does not recover missing vertical observations. Check a large ensemble of overhead views for regional coverage drift before using this mapping in the game. A single camera's apparent opacity can differ greatly from geographic cover.

Keep a common coarse field when changing LOD. Average the generated fine structure over increasing footprints and check that the resulting coverage is consistent across transitions. Include motion, cloud penetration, the view from below and strong side lighting in later tests. Retain native crops for visual review. Both a blurry field and an unnaturally sharp field can be perfectly repeatable.

## Local shape and cost

The flight probe blends three types of organization within a weather region. Broken low cloud can gather along irregular cellular rims. Greater low-level coverage fills the cells, leaving gentle relief and scalloped seams in connected decks. Stronger surface flow favors elongated clusters. Moist unstable regions develop groups of larger updrafts with dry flanks. The weights vary continuously and use body-fixed noise. These are visual hypotheses. Wind is a proxy for orientation, and there is no land mask or resolved vertical wind profile.

Count the visible pixels and the work along their view and sunlight rays when estimating cost. ASVC already stops the main march at transmission below 0.008. Dense coverage can cost more because almost every ray needs lighting. A test that reused the last lighting value for up to 220 m in stable cloud after transmission fell below 0.72 shifted mean RGB by roughly 3% of full scale in the nadir view. Keep independent lighting samples.

The offline cache stores only the four inputs to the density function (coverage control, stability, base offset and upper-layer potential). A 512 by 512 RGBA16F tangent plane spans 65.536 km with 128 m texels and costs 2 MiB. It is regenerated each trial. A camera ray and its associated sunlight rays use the same cache and transition back to direct evaluation over the outer 2.49 km of each side. Local erosion, density, volume integration and shadows retain their full spatial sampling.

The probe reuses unused temporal constants for its fixed camera basis. A future runtime local cache will need dedicated constants and a body-fixed anchor that stays still between updates. Test camera translation, anchor crossings, direct fallback at grazing angles, time jumps and interpolation between updates before enabling this in KSP. Shader timing queries and staging readbacks belong only in the offline tool.

## Earth generator

The [probe guide](../tools/weather/README.md#synthetic-earth-weather) gives reproduction steps, provenance and calibration results.

**Seasonal geography.** The atlas stores twelve monthly means of total cover, water vapour, precipitation, boundary layer height, surface flow and 500 hPa flow. The shader interpolates between adjacent month centres in geographic coordinates. Cover biases the threshold for cloud formation. Water vapour and rainfall favour deep clouds and high ice. Boundary layer height and rainfall influence stable decks. These are visual proxies. The atlas contains neither observed layer fractions nor individual storm tracks.

**Time and motion.** The offline Earth clock starts on January 1 and maps a 365.2425-day year onto the 366 day-of-year bins of the source. Six overlapping 12-hour intervals supply at most 24 midlatitude systems. Every candidate has its own random stream. Evaluate the winds at birth, then compute a position, size, orientation, strength and winding angle from elapsed time. A smooth lifetime envelope reaches zero before its interval drops out. Two moving noise fields overlap across 36-hour windows. Their normalized weights keep variance approximately constant as one replaces the other. Only small relative times reach the shader. Reversing time needs no history.

**Regional structure.** The generator spreads lift over a larger area than the core of a system. The most strongly wound regions require both sufficient strength and maturity. Weaker systems stretch into fronts with a dry slot and broken wake. Drier climates limit how much lift turns into cloud. This is a visual representation of circulation. The generator does not solve a pressure field.

In the midlatitudes, two successive rotations bend the backtraced air mass on the sphere. Each rotation varies with position along its axis. A broad irregular displacement breaks up the arcs. Cloud banks and narrower filaments sample this shared path at different scales. The filaments also shift with the separation between the lower and upper trajectories. The shader evaluates the deformation directly at the requested time, so a seek requires no stored flow history.

The shader blends this structure with independent cloud patches. Upper wind speed increases alignment of broad features, the velocity difference between levels affects regional bands, and cloudy, low-precipitation climates favour organized low decks. These proxies vary with the monthly atlas and have independent weights for the different spatial scales. Fine breakup retains more freedom than the main bands. The three extra volume samples per air mass replace three paired wind stencils with single samples, keeping the lookup count unchanged.

In the tropics, the shader generates low cloud, rising cores and high outflow separately. High ice can extend beyond narrow updrafts. Stable marine air favours broad banks. Finer pockets combine three scales whose spacing and orientation vary by seed window. This reduces a persistent six-point pattern in low-cloud Fourier power. Outside the tropics the model estimates layer occupancy and solves for a common amplitude using the overlap model. The two models blend across the subtropics. Water, ice and instability remain synthetic conditioning values. The [tropical diagnostics](../tools/weather/README.md#tropical-organization-and-repeated-patterns) measure the layer distributions, connectivity and spatial spectra independently of optical thickness.

**Limits.** This is a statistical graphics model. The current tracks can crowd together and the weakening curl can unwind. Mean winds do not resolve individual weather events. The comparison uses few independent dates and the atlas itself supplies the annual geography target. Seasonal variation at each launch site, tropical cyclone tracks, station constraints and a separate Kerbin climate remain open. Inspect the upper layer in close flight views. The local adapter still uses a limited set of vertical profiles.

## Runtime integration

The KSP plugin passes universal time in seconds, a 64-bit weather seed, the home body identifier and three geographic directions. It queries KSP for the latitude and longitude of each moving frame axis in world space. The resulting matrix projects rays onto the prime meridian, north pole and eastern equator. This keeps the climate fixed to the body as local detail drifts. The Earth profile, an Earth or Kerbin body name and a radius between 6,300 and 6,450 km are required. RSS can rename its Kerbin template after loading.

The native evaluator in `native/weather.h` and Python use matching SplitMix64 streams keyed by seed, signed time window and candidate number. `native/earth.h` holds three pairs of 720 by 360 textures. Two bracket the requested minute and the third can be built ahead. A 180 by 90 pair gives an immediate preview on a cold start or large seek. The incremental payload including the seasonal atlas is about 8.7 MiB on the GPU before driver overhead. The native evaluator also keeps the 2.64 MiB atlas in host memory.

Each camera submission can generate one preview, one 90-row strip or no new weather. The render thread advances a copy of the schedule and publishes it after submitting the D3D11 command list. Only completed pairs can be sampled. Each slot retains its constants across interrupted builds. Changing the body, provider, seed or shader invalidates old samples. A time jump resets temporal history. The game never reads the generated maps back to the CPU.

The replay atlas uses layer fractions and liquid and ice water paths to estimate regional cloud cover. Flight, sun rays and resolved orbital detail use that support without a second water-dependent extinction multiplier. The volume adds moving banks and pockets below the resolution of the global maps. Orbit approximates the column. Its two hemisphere textures are keyed by absolute game minute. While they rebuild, the shells read complete geographic maps directly. A missing archive or failed initial shader compilation lets KSP finish loading with ASVC clouds disabled. Check the ASVC toolbar panel and KSP.log for the error. A failed reload retains the previous shaders.

### Orbital detail and flight cost

The Earth preview has two distinct atlases. The seasonal atlas supplies the weather generator. Its output has half-degree spacing, roughly 56 km at the equator. The renderer also bakes a 1024 by 512 formation atlas once on the GPU from ASVC's existing noise volume. This second atlas adds about 2.67 MiB including mipmaps and no new files. Its RGB channels carry signed variations in low cloud, middle deck and ice coverage around a neutral value of 0.5. Alpha carries variation in cloud-top height. Baking unlit masks lets the sun move without baking again.

The Earth orbital shader intersects the low, middle and ice shells separately. Each lower deck samples its own fraction and mask at the hit point. Low and middle coverage share a regional correction. The middle deck casts onto the lower one, and their projected shadows combine on the ground. The lower two decks have finite radial bounds. Near the limb, the shader samples three positions along the near part of the chord and tapers coverage near the upper boundary. Elsewhere it samples the midpoint. Ice remains a thin shell. The shader reconstructs normals from screen derivatives of the filtered cloud-top positions. For each deck the terrain shadow follows a ray from the receiver towards the sun. A resolvable offset in low orbit uses the same formation masks as the visible layers, with a filter width based on pixel size and the apparent diameter of the sun. Distant shadows blend back to cached layer fractions. The shadows combine by multiplying transmittance, with the profile strength applied once. A narrow veil blends cloud silhouettes at the limb. Lower air warms at twilight while the outer fringe stays blue. This visual approximation follows the layering in [NASA’s ISS sunset photograph](https://science.nasa.gov/earth/earth-observatory/sunset-from-the-international-space-station-44267/). Check its combined brightness with Scatterer in game. In flight, stable banks taper towards drier edges by raising the base and lowering the top. Each sample blends three projections by surface normal. The two lower scales use different orientations and smooth geographic displacements. Filtering follows projected footprint. The hemisphere cache retains its current complete map while baking the next minute. A cold start or large seek uses the geographic preview.

At low sun angles the shader estimates the depression of the horizon at cloud height from the body radius. A sample toward the sun estimates which slopes face the light. This gives an opaque deck highlights and shaded recesses independent of ground illumination. It approximates local relief and cannot cast long shadows from distant towers. Flight inside the atmosphere still uses the three-dimensional density field.

In both weather modes, flight at every resolution divisor can spread the expensive ray samples across frames. A new view normally starts with two frames at the full configured grid. With a stable history the shader traces one position per two by two block into a compact viewport. It can switch to one per three by three block after six frames of history when the camera is moving slowly, and to one per four by four block after twelve frames on settled unpaused views with an internal grid of at least 1280 × 720. After twelve unchanged paused frames, the cloud image is reused while depth and resolve still run every frame for foreground effects. The other positions reproject the previous image using cloud distance and the previous camera. If depth, bounds or parallax invalidate the sample, a depth-aware estimate from the current rays fills the gap. Only newly traced pixels add to the observation count.

The log reports the spacing as `stride`. During the transition to orbit the volume and shell sample the same rotating positions and blend before reconstruction. A high-altitude camera orbit can use stride two even when moving the eye several kilometres invalidates history. This requires consecutive frames, a stable lens, slow weather and a distant volume view. On a reset the shader reconstructs missing pixels from current-frame neighbours only, including shadows. Thin cloud edges can soften during the turn. Skipped frames, major time jumps and unrelated camera cuts still request full updates. Diagnostic views still trace the full grid. Check for temporal trails on thin cloud edges, particularly against moving craft. A fixed camera benchmark cannot reveal all motion artifacts.

Replay flight reads the low and middle opacity masks from the orbital atlas at a 12 km footprint. Each lookup uses its own wind and epoch interpolation in geographic coordinates. The square root of filtered opacity supplies regional support, modulated by the local layer fraction. The local model still controls cloud type, vertical structure, convection and fine detail. Thin ice and lighting can still differ between the two views. These lookups add work in dense regions. During the switch from the preview or a delayed blend, the renderer shortens history for 16 frames and caps grid spacing at two to avoid retaining obsolete clouds.

In annual replay the renderer builds two 900-second weather maps. During a cold start it fills up to 1/16 of each map per frame, starting with the current map. A preview covers the initial wait. For the first 18 seconds of an advancing epoch at normal speed, the next map receives 1/256 per frame. Time warp can increase the batch size. Each viewport uses the exact epoch time and the renderer generates mipmaps only after the last batch. Paused views finish the pair before reusing a converged image.

During pure zoom-in, a projected area increase above 7.5% and up to 24% can use `stride 2x1`. This alternates columns each frame while tracing every row. It requires at least three frames of history and slowly changing weather. Above the cloud ceiling, shallow views keep full updates because distant silhouettes lose detail. Larger zoom jumps also keep full updates. Deploy the native plugin and HLSL together because both components interpret the compact viewport layout.

At 32 steps a cold frame uses a blue-noise displacement spanning 55% of an altitude interval, rising to 80% with history. For long grazing intervals the density and lighting paths share a piecewise linear weather estimate with a midpoint correction. The view ray attenuates fine erosion according to distance, pixel width and half the probe interval. Refinement uses its shorter interval to preserve local detail. An empty low and mid-level envelope alone cannot rule out a tower. The renderer can reuse a known inactive storm tile when the entire segment fits inside that tile.

In low flight with replay weather, neighbouring rays can cross a cloud bank at the same lighting intervals and produce horizontal stripes. The renderer uses the existing blue-noise sample to stagger the shared distance grid by up to half an interval in either direction. The shift vanishes at the sea tangent and on steeper downward rays. It fades out between 35% and 72% of the configured cloud-top altitude, before the descending-ray schedule takes over. The configured step count stays the same.

The design draws on the temporal sampling discussion in [Schneider's GDC 2022 presentation](https://media.gdcvault.com/GDC%2B2022/Speaker%2BSlides/TheReal-timeVolumetricSuperstormsOfHorizonForbiddenWest_Schneider_Andrew.pdf#page=40) and the camera reprojection discussion in [Hillaire's Frostbite course notes, section 5.5.3](https://media.contentapi.ea.com/content/dam/eacom/frostbite/files/s2016_pbs_frostbite_sky_clouds.pdf#page=36). The implementation uses ASVC's existing frame history and shader code.

The flight renderer also bakes the sun optical path into a 128 × 128 × 96 tangent-radial lighting volume (RG16F, 12 MiB double-buffered, 250 m horizontal voxels over a 32 km local tangent plane and 93–130 m radial altitude voxels spanning `[0, ceiling + 200 m]`; `LightSlice`, 16 interleaved altitude slices per frame across 6 frames, published only after the command list executes). `lighting()` reads the two trilinear channels instead of running the 15-probe `optical()` shadow march per lit sample. The volume keeps its completed buffer active during routine horizontal drift (> 5.76 km), sun, weather-phase, Earth-blend, cover, scale, or radius refreshes; its lifetime is decoupled from screen-space `historyReset` so camera rotations preserve the cache, while skipped render events, large jumps, provider transitions, or geometry changes hard-reset it. Baking is skipped above `ceiling + 16.5 km`. Across the volume's outer shell and for hits nearer than 2.5–5 km the procedural march covers the sample (a 250 m voxel cannot carry the local shadow gradient across a nearby bank). An integer voxel hash replaces world-space `sin(dot(...))` jitter to avoid float32 precision loss at Earth radius, and radial slice alignment removes the diagonal corduroy striping seen with an earlier world-axis 128³ cube. The sky-occlusion probes and ground shadows keep their per-pixel jittered paths. On the offscreen harness the volume removes about 18% of mean GPU frame time overall (~23% at divisor 2, and 45–47% on dense overcast decks). The full-grid fixed-resolution integration and stored 64³ density cascades prototyped alongside it did not pass their gates: tracing every pixel with procedural density costs 7.5–10× the settled sparse path, and the near-field fixtures (sub-metre cloud edges, 1080p wall grain) require sub-voxel procedural density. The lighting volume is enabled by default; `Configure(0)` selects the previous path for A/B captures.

For distant flight views, atmospheric perspective shifts the colour of clouds while keeping full opacity contribution out to 95 km. Between 95 km and 220 km, low clouds taper down to 13 percent visibility contribution while higher clouds keep full contribution. Air in front of shaded banks darkens between 8 km and 36 km. There is no precipitation pass.

### RSS flight check

A vertical launch from Cape Canaveral verified that the weather lookup and KSP agreed within 0.000002 degrees at the pad (28.55° N, 80.66° W). In the Earth preview on an RTX 2070 SUPER with 3840 × 2160 output and a 1920 × 1080 flight grid, the in-game profiler showed 40 FPS on the pad versus 57.5 with ASVC off. The tracking station reached the 60 FPS cap in both cases. These are rolling 200-frame samples with VSync enabled. They cannot isolate GPU time.

The first flight exposed a sampling change at 66 km. The old renderer traced the entire grid while blending both layers, dropping to 8.5 FPS at 72–77 km. The ascent benchmark follows a moving camera near 85 km to exercise that blend separately from the game.

### Remaining work

- Check more coastlines, sustained warp, transitions from preview to full maps and shadows across the handoff. Inspect the thin bright line at the horizon near cloud base and the smooth appearance of dense overcast from above at native display resolution.
- Measure incremental CPU and GPU time in KSP, including cold shader compilation. Compare direct sampling with the offline local cache. Keep the preview optional until frame cost and compatibility are established.
- Refine regional structure separately from vertical profiles. Test open and closed cells, cloud streets, congestus, anvil outflow and independent ice. Evaluate launch sites separately before adding observation constraints. Kerbin needs its own geography.
- Future renderer-field experiments worth keeping separate from weather generation (`native/weather.h`, `native/earth.h`, `tools/weather/**`, `tools/bake.py`) and the `frame[36]` submit layout:
  - Incremental slab reuse when the lighting volume re-anchors (copy retained voxels and bake only newly exposed slabs) and caching sky-occlusion / ground-bounce probes.
  - A conservative empty-space occupancy mip chain (requires an explicit max-pool pass; D3D11 `GenerateMips` only averages).
  - Unifying `Orbit`, `distantDeck`, and `sunMap` onto shared coarse field/occupancy lookups while keeping twilight, horizon-dip, and limb veil as shading functions.
  - If spatiotemporal blue noise (STBN) is revisited, generate a license-clean 3D void-and-cluster scalar texture (e.g. 128×128×64 R8, 1 MiB, point-sampled, indexed by each pixel's sample count); NVIDIA's STBN SDK is non-commercial while this repository is MIT.

### Performance targets and compatibility

- Prefer the existing D3D11 shader model 5 pixel passes and ordinary texture formats. Use a small render target per update, bounded strips, mip filtering and no synchronous readback in KSP. The offline probe reads back results to score them. Keep the current procedural path available on resource or shader failure. Test lower-end hardware before enabling by default.
- No mandatory KSPBurst or simulation plugin. If decompression or I/O requires a worker, use one, with immutable inputs, a latest-request queue and generation IDs. Discard stale results after time warp, planet changes or reloads. No worker access to Unity objects, no waits under the render lock. Reset temporal history after discontinuities. During extreme warp evaluate the destination directly, then refine from a coarse preview.
- Targets for additional work are under 0.1 ms main-thread time per frame, 5% of one CPU core sustained, 0.5 ms amortized GPU time, 64 MiB host memory and 32 MiB VRAM. Profile cold entry, steady flight and sustained warp separately, including the 95th and 99th percentiles. The existing orbital cache is outside these incremental budgets.
- Target a few MiB of additional data. Twelve 256 by 128 two-map climatology frames take 3 MiB uncompressed. Ten Earth years (1951–60) of 512 by 256 twelve-channel maps every six hours take 21.4 GiB. Prefer seasonal maps and procedural systems. If useful, compare sparse tracks with direct maps at equal storage cost. Avoid finite replay endpoints and mandatory archives.
- Keep EVE/RSSVE compatibility limited to the existing Earth weather override. Leave other bodies, auroras, city lights, physics and Scatterer alone. Treat external weather providers as optional read-only inputs. Never package third-party code or raw observations with the game.

## Calibration and gates

Start with [ERA5 single levels](https://doi.org/10.24381/cds.adbb2d47) via the [public ARCO archive](https://github.com/google-research/arco-era5). These are model-assisted estimates. [Early years are less constrained](https://doi.org/10.1002/qj.4803). Score global conditions with area weights, plus separate windows at Cape Canaveral, Baikonur and Kourou. Keep the oceans in the global test because they dominate orbital views. Expand to additional seasons, hemispheres and dates before selecting a final resolution.

For independent checks use [ISCCP](https://www.ncei.noaa.gov/products/international-satellite-cloud-climatology) for joint cloud properties, [MODIS](https://science.nasa.gov/earth/earth-observatory/cloudy-earth-85843/) for geography and [NOAA surface observations](https://www.ncei.noaa.gov/products/land-based-station/integrated-surface-database) near launch sites. Match station time, elevation, reporting limits and quality flags. Missing high-cloud reports are unknown. Weight station residuals locally, with a distance taper. Check data licensing and record transformations and attribution before distributing any derived product.

Compare coverage distributions, clear and overcast regions, directional structure and multiscale contrast. Check seams at the poles, longitude wrap and hemisphere joins. Check temporal continuity, reverse seeks, saves and changes in resolution. Inspect native-resolution visual crops after numerical checks. A smoother map may score better on pixel error while losing important structure.
