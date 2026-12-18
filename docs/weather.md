# Weather generation in ASVC

**Offline experiment.** The game generates procedural weather for the home body and builds its own GPU maps for distant views. The climate experiment runs separately and adds no downloads, dependencies or historical data to GameData.

See the [weather probe guide](../tools/weather/README.md) for commands, encodings and measured results. See the [project README](../README.md) for installation and orbital rendering.

## What works today

The probe starts with a known weather snapshot and measures how much structure survives compression and procedural reconstruction. The six initial snapshots average 234 KiB each after compression. The global probe produces coverage and opacity maps. The flight probe uses the same compact inputs to drive the production density and lighting functions.

The encoder receives low, middle and high cloud fractions from reanalysis. It withholds total cloud fraction for scoring. Both come from the same model, so a low error measures reconstruction fidelity. It cannot establish forecast skill or demonstrate that a synthetic generator produces realistic weather.

The encoder produces two RGBA8 maps. The first stores low, middle and high fractional cover plus column liquid. The second stores column ice, convective potential and east/north surface wind. The surface wind is only a proxy for organizing low clouds. Upper air needs its own motion before implementing realistic shear. Use independent diagnostics for area covered, optical thickness and apparent brightness. Avoid fitting photographed white pixels as cloud fraction.

## Spatial scales

The [offline probe and results](../tools/weather/README.md) use three scales. In the first prototype, multiplying periodic noise by coverage times its complement placed the most noise in partly cloudy regions. The one-degree grid had already lost many directional structures there. Repeating the same detail in opacity made it more visible.

1. **Broad cover.** Reconstruct three layers and five conditioning fields from two 360 by 180 textures. Estimate combined cover between the maximum and random overlap limits.
2. **Regional structure.** Encode how much the estimated cover at half-degree spacing differs from the filtered base. Apply modest edge pre-emphasis before packing this difference. Decode to a single 720 by 360 R8 texture with a neutral value of 128. Add the signed correction before procedural detail. This costs one extra bilinear fetch and about 253 KiB of GPU storage per active snapshot. The correction belongs to its particular encoded base and must update together with it.
3. **Fine texture.** Bend the sampling coordinates on the sphere, average along the wind and blend a rotated second sample. Use restrained contrast on sheets. Avoid applying the same strong texture again in opacity. This is procedural detail with a limited amplitude, not a mathematically isolated high-pass signal.

This benchmark uses higher-resolution layer inputs to supply the regional band. It does not solve how to create that band across arbitrary game time. For synthetic weather, form it from moving front boundaries, convergence and organized cells. Evaluate the band with the same system positions and lifetime weights as the broad cover. Test a stationary camera, time warp and reverse seeks. Do not replay a fixed map of regional anomalies over changing conditions. A correction to combined cover alone cannot assign altitude or replace the per-layer density and lighting model.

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

The probe reuses unused temporal constants for its fixed camera basis. Runtime integration will need dedicated constants and a body-fixed anchor that stays still between updates. Test camera translation, anchor crossings, direct fallback at grazing angles, time jumps and interpolation between updates before enabling this in KSP. Shader timing queries and staging readbacks belong only in the offline tool.

## Proposed runtime design

The aim is plausible weather for a location and season at any game time. The following design still requires a seasonal atlas, a generator for moving systems and integration with KSP.

1. **Offline climate.** Build monthly maps of cloud regime probabilities and typical moisture, instability and circulation. Climate belongs in body-fixed coordinates. Calibrate RSS Earth with global data and score launch regions separately. Use Kerbin geography and configurable physical length scales for Kerbin. Never apply Earth coastlines to Kerbin.
2. **Synoptic weather.** Generate persistent systems with deterministic seeds, tracks, wind, fronts and lifetimes. Evaluate a bounded set of overlapping time windows from planet, seed and universal time. Advect fronts and fine detail separately. A stationary coastal deck can have moving cells. A cyclone should have a cloud shield, dry intrusion, trailing front and a broken wake. The current four fixed curls and global six-hour loop are the baseline.
3. **Regional organization.** Blend continuous weights for suppressed, broken, sheet, frontal, convective and ice cloud. Separate the arrangement of cells from vertical structure. Add open and closed cells, cumulus streets, congestus and anvil outflow where the inputs support them. Thin cirrus may coexist with any lower layer. Avoid drawing every cloud family with a separate pass.
4. **Rendering.** Compute coarse conditions once on the GPU. Feed the same fields into the volume, its sun and terrain shadow rays, the low-orbit shells and the distant maps. Preserve current handoff distances. Reuse the dual hemisphere maps and their strip scheduler. Keep the numerical experiment in geographic coordinates for comparison to ERA5. Convert to sphere directions at runtime. Never scroll the underlying climate with the shader's wind basis.

Connect the distant textures first, then the low-orbit shells, flight volumes and shadows. Verify that they share the same weather at handoff. Repeat stock and RSS camera, depth, overlap and performance checks before switching defaults.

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
