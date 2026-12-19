# ASVC weather probe

These offline probes test the [weather design](../../docs/technical-note.md) independently of KSP. They require Windows x64, D3D11 feature level 11 or higher and the Python build dependencies. The probe can compile without a KSP installation. Only fetch.py, stations.py and the optional climate.py --fetch step need network access. From the repository root with Python 3.12, run

```powershell
python -m pip install --target .build/deps -r tools/weather/requirements.txt
python tests/weather.py
python tools/weather/fetch.py
python tools/weather/stations.py
python tools/weather/evaluate.py --compile --compare-warp
python tools/weather/local.py
python tools/weather/local.py --bench
python tests/weather.py --snapshots --local --bench
```

For global maps alone, skip the station and local commands and run `python tests/weather.py --snapshots`. The local views require the default September 2017 snapshot. The stations step is optional. Pass one or more UTC hours such as `2017-09-08T12` to fetch.py to select dates. Evaluation processes every cached NPZ. The snapshot test requires all six default hours. Recompile after changing C++ or its includes. HLSL is compiled on each probe run. Hardware is the default and `--compare-warp` repeats each case using the D3D11 software rasterizer. The offline tool deliberately reads pixels back for scoring.

## Synthetic Earth weather

These commands run the independent seasonal generator. Install the dependencies above. The first command downloads about 263 MiB into the ignored build area. To rebuild from cached inputs, omit `--fetch`. The preview requires no snapshot downloads. The calibration command uses the six default snapshots from fetch.py. Run the tests without flags for the data-free subset.

```powershell
python tools/weather/climate.py --fetch
python tools/weather/synoptic.py --compile
python tools/weather/local.py --synthetic
python tools/weather/fetch.py
python tools/weather/calibrate.py
python tests/climate.py --gpu --local
```

Look in `.build/weather/climate/`. The twelve monthly fields in `earth.bin` occupy 2,764,800 bytes. Each of two RGBA8 textures stacks twelve 240 by 120 grids from January through December, north up with longitude starting at 180 degrees west. Texture A stores cloud cover, column water vapour, daily precipitation and boundary layer height. Full scale corresponds to unity, 70 kg/m², 30 mm and 2 km. Texture B stores eastward and northward winds at 10 m and 500 hPa. Codes 1 to 255 span ±16 and ±40 m/s respectively. The manifest in `earth.json` records source hashes and quantization errors.

Use `synoptic.py --days 250 --seed 73129` to reproduce the default preview. Negative days and dates beyond the first year are valid. The GPU writes two 720 by 360 RGBA8 textures with the same channel meanings as the reconstruction probe. The preview converts these into the compact format for compatibility with the existing visual tests. The `synthetic/` directory contains maps, a globe and the preview settings. Running `local.py --synthetic` renders the latest preview with the flight adapter. The synthetic camera set includes broken cloud at 20°W, the deck and nadir views at 3°W and an additional straight-down view at 12°W, all at 10.5°S. The growing-cloud camera is at 3.5°W, 6.5°N. The Florida camera is south of the Cape at 80.5°W, 26.5°N. The lower right tile of the overview is an unscaled excerpt of the 4K deck view. Other dates or seeds may leave a view without enough edges or interiors to score. Use the default preview for regression tests.

In `comparison.png` the upper row compares the atlas to an average across twelve years sampled once per month. The bottom row compares two individual weather patterns with independent system locations. `calibration.json` measures the generated half-degree maps before preview compression. Global means and errors use latitude area weights. The annual comparison gives each month equal weight. The six historical snapshots are a small calibration sample.

Each seasonal calibration map samples the centres of half-degree cells. Take alternate quarter-degree ERA5 nodes starting at 89.75°N, 179.75°W to match the shader. Averaging only the reference over cells suppresses fine structure and lengthens dense runs. The separate snapshot reconstruction experiment below still uses area averages.

| Half-degree grid statistic | Six ERA5 snapshots | 144 synthetic maps |
| --- | ---: | ---: |
| Mean cloud cover | 62.61% | 62.54% |
| Area below 10% cover | 12.44% | 10.33% |
| Area above 90% cover | 39.60% | 37.57% |
| Standard deviation of 1° means | 34.90 pp | 34.01 pp |
| Standard deviation of 5° means | 29.07 pp | 29.12 pp |
| Standard deviation of 15° means | 21.72 pp | 22.10 pp |
| Mean absolute change over 1° east | 11.33 pp | 10.87 pp |
| Mean absolute change over 1° north | 14.75 pp | 13.86 pp |

The annual map differs from its own climate input by 3.30 percentage points on average. Mean cover within 2° of Cape Canaveral, Baikonur and Kourou differs by −2.0, +3.2 and +5.6 points. The six-hour change in one synthetic example was 15.1 points against 19.5 for the one reference pair. More time series and independent sites are needed.

On the development GPU, the median draw took 1.33 ms for a full refresh. Four strips gave identical bytes, with median, 95th and 99th percentile times of 0.348, 0.407 and 0.408 ms per strip. In separate 24-map runs, some 95th percentiles exceeded 3 ms. The cause of these spikes remains unresolved. The full-grid test drops the first four valid timings of each 36-map batch. The strip test drops the first eight valid timings across 19 maps. The timers exclude shader compilation, host setup, waits and readback. Python took about 0.39 ms to prepare the 1,200-byte record per update. This exceeds the proposed main-thread budget if repeated every frame. The native scheduler prepares constants only on the first draw for each sample. A separate run with 64 widely spaced seeks measured about 4 microseconds per preview request at the median. This measures CPU time for scheduling and record generation with the atlas resident. It excludes D3D calls and KSP overhead.

The reverse seek produced identical maps. The native timeline test also checks the preview size, interrupted strip writes, resource generation changes and both adjacent samples after a reverse seek. The native probe logs the selected slots, blend, reset flag and CPU microseconds per request to stderr. Across tested window, month and year boundaries, the largest area-averaged change in two seconds was under 0.012 percentage points. The D3D11 software and hardware comparison uses all eight channels of one time sample. These checks do not cover vertical motion, local time interpolation or camera movement.

### Tropical organization and repeated patterns

The calibration report includes separate measures for total cover and the low, middle and high layers. For cloud connectivity it counts east-west runs above 70% cover between 20°S and 20°N, joining runs across the antimeridian. It weights lengths and counts by latitude before dividing. Layer overlap counts the fraction of the belt where every layer exceeds 50% cover. ERA5 total cover is a separate diagnostic in the source data. The synthetic total uses the overlap approximation.

| Tropical diagnostic | ERA5 | Synthetic |
| --- | ---: | ---: |
| Mean run of dense cloud | 4.88° | 4.22° |
| Mean run of dense high cloud | 5.30° | 5.40° |
| Mean low / middle / high cover | 26.0 / 17.3 / 37.9% | 27.5 / 17.9 / 39.9% |
| All three layers above 50% | 1.36% | 1.51% |
| High above 50% with middle below 20% | 21.16% | 18.53% |
| Sixfold amplitude of mean low-cloud spectrum | 0.25 dB | 0.17 dB |
| Mean sixfold amplitude of single low-cloud maps | 0.61 dB | 0.58 dB |

Inspect `spectrum.png` alongside the cloud maps. The 2D FFT uses 45 patches per map, each 24° square on a half-degree grid, centred at 12°S, the equator and 12°N. The spectra give each patch equal weight. Subtract the Hann-weighted mean, apply the separable Hann window, normalize for window energy and average power before computing RMS in each wavelength band. The plot uses a shared logarithmic scale. Wavelengths are angular.

The `fft` section of `calibration.json` compares the average 2D power at corresponding frequencies, preserving direction. Use the Whittle-style excess loss `r - 1 - ln(r)` with `r = ERA5 power / synthetic power` and a floor of 1e-15 on both powers. Average within each wavelength band (1–2°, 2–4°, 4–8°, 8–24°), then equally over bands and layers. This keeps the many fine bins from dominating the centre. The reported similarity is `exp(-mean loss)`, with 1 for an exact match. The dB error weights every bin equally inside the same frequency disk. Both measures omit the mean and frequencies at or above one cycle per degree.

| Tropical spectrum | Similarity | Mean absolute error |
| --- | ---: | ---: |
| Total | 0.987 | 0.76 dB |
| Low | 0.988 | 0.40 dB |
| Middle | 0.977 | 0.54 dB |
| High | 0.969 | 0.68 dB |

The combined score of 0.980 measures agreement on this calibration sample. Overlapping patches and correlated layers limit statistical interpretation. The score cannot establish forecast skill, visual realism or correct placement. Keep the connectivity and layer checks alongside it.

To catch six-point patterns near the centre, sample log power at 144 equally spaced angles per ring and take twice the magnitude of its sixth angular Fourier coefficient in dB. Report the peak across integer radii at wavelengths of 3–8°. The mean spectrum reveals a persistent orientation. Measuring each map first also catches patterns that rotate between dates. A nonzero value occurs in the reference as well.

The separate repetition check subtracts a 1° Gaussian blur, then uses inverse Fourier power to find the strongest normalized circular autocorrelation at displacements from 3.5° to 11°. The report averages the 90th percentile across patches for each date. A repeated tile can raise this score. Real cloud streets and long fronts can also raise it. Inspect individual layers even when total coverage passes. Synthetic high cloud still has excess contrast in the 8–24° band. These checks do not constrain individual billows or measure visual quality in flight.

### Midlatitude flow

The `flow` section measures total and low cloud between 20° and 50° in each hemisphere. First smooth cover with a 0.75° Gaussian. Square the complex gradient so that opposite edges of a band have the same orientation. The magnitude of its local average, weighted by edge energy over the belt, measures directional coherence at a 2.5° smoothing scale. Zonal bias measures the preference for east–west bands.

For the correlation matrix, normalize the squared gradient averaged at 1° by local gradient energy plus 0.0004. Remove the mean orientation and correlate the remaining field over half-degree displacements up to 10° in both directions. Longitude wraps. Latitude uses only overlapping pairs. The error is the RMS difference between mean correlation matrices. These distances are in map coordinates. The comparison cannot identify a physical cause for any particular band.

| Belt and field | Coherence, ERA5 / ASVC | Correlation 8° east, ERA5 / ASVC | Matrix error |
| --- | ---: | ---: | ---: |
| Southern total | 0.543 / 0.535 | 0.179 / 0.158 | 0.032 |
| Southern low | 0.534 / 0.532 | 0.211 / 0.157 | 0.034 |
| Northern total | 0.523 / 0.518 | 0.156 / 0.139 | 0.031 |
| Northern low | 0.499 / 0.515 | 0.134 / 0.132 | 0.024 |

The `seasonal_flow` summaries group synthetic maps into three-month seasons starting in December, March, June and September. For example, northern low-cloud coherence was 0.537 in December–February and 0.493 in June–August. Six snapshots cannot establish the seasonal distribution. Inspect individual scenes for parallel bands with implausibly uniform spacing, especially in the Southern Hemisphere.

## RSS renderer preview

After building the atlas and installing the normal project build dependencies, run `python build.py --earth-preview`. Use `--ksp` to specify the game folder for compilation. The build verifies the cached atlas against its manifest. It adds the atlas and generator only to `dist/earth-preview/GameData`, where it enables `earthWeather` in the RSS profile. Both public ZIPs exclude the generated data. Keep the preview local.

The build runs `tests/earth.cpp` on D3D11. It exercises shader fallback, the two camera paths, partial builds, time interpolation, depth rejection, camera motion, reverse seeks, orientation and seed changes. The default 640 by 360 test exercises temporal history at half resolution. For 1920 by 1080 output with both camera divisors set to one, run `.build/earth.exe --full` followed by `python tests/check_earth.py`. This checks the matched orbit cameras for byte equality and tests for visible repetition at both projected texture periods.

For GPU timings, run `.build/earth.exe --bench` followed by `python tests/check_earth.py --bench`. The benchmark uses a 3840 by 2160 output, a full-resolution orbital pass and a half-resolution flight target. Four scenes hold the camera and time fixed near Cape Canaveral, including a horizontal view from 250 m. The ascent starts at 85 km looking toward the horizon and advances 20 m and 40 ms of game time per frame. After warm-up each scene records three groups of ten frames using D3D11 timestamps. Readback is outside the timed intervals. The checks flag low contrast, excess grain, repeated orbital detail and systematic brightness differences between sampling positions. The same run captures seven more orbital views outside the timed intervals. The shadow-on and shadow-off pair uses a constant sand background and a low sun to isolate surface darkening. The disk, map and zoom views test two-dimensional autocorrelation over local crops, including diagonal offsets. The dawn and dusk views reverse sunlight at fixed weather to check that small highlights respond. Inspect `.build/earth-{disk,map,zoom,oblique,dawn,dusk,pad,horizon,deck,ascent}.rgba` at full resolution as well. These RGBA8 images use a constant background and synthetic depth. The timings exclude KSP, terrain and other mods.

## Reconstruction files

See `.build/weather/summary.json` and each UTC subdirectory. All generated data stay outside both distribution archives.

- `comparison.png` shows the production low deck at a fixed time, total cloud cover from reanalysis, reconstructed cover and unlit opacity. The low deck alone is a structural control and has no total-cover score.
- `atlantic.png` compares the previous prototype, revised fine detail alone, the full reconstruction and the reference in identical 400 by 340 pixel crops. Inspect September 2017 for the curved low-cloud bands.
- `cover.png`, `opacity.png`, `previous.png`, `previous_opacity.png`, `convection.png`, `control.png` and `reference.png` are separate 1440 by 720 fields. `globe.png` projects opacity onto an unlit sphere.
- `conditions.bin` contains one packed 360 by 180 RGBA map. Each high nibble holds a channel of texture A and each low nibble one of B. Low, middle and high cover are linear. Liquid and ice use the square root of column mass capped at 1 kg/m². CAPE uses the square root of energy divided by 4000 J/kg, clamped to unity. Wind code 8 denotes calm and each step is 4 m/s.
- `regional.bin` packs two 4-bit signed correction indices per byte, west pixel first. The lookup table in evaluate.py expands each to an R8 texel before GPU interpolation. Both grids start at the northwest corner with longitude wrapping at 180 degrees. The files have no header and belong to this experiment only.
- `ceilings.json` contains nearby reports for Cape Kennedy and Patrick. Quality codes 1 and 5 are accepted within 30 minutes. An unlimited ceiling and a missing observation are distinct. Reports are independent diagnostics and do not change the generated fields.

## Separate placement and appearance checks

The placement checks average both fields in 1° and 5° blocks before comparing them. The 1° test also scores regions with 20–80% mean cover. Within-block rearrangement of cloud that preserves area averages leaves these scores unchanged. Native-grid errors and spectra below remain available to diagnose the encoder. They are excluded from the visual acceptance criteria.

## Global reconstruction results

The dates span 1951 to 2022 and include two hours six hours apart. The small sample includes calibration dates. Reproduce the following with the defaults above. Values average the six per-date results. Errors are area-weighted absolute differences in percentage points against ERA5 total cover. Partial means reference cover between 20% and 80%. Regional error compares the difference of Gaussian filters with standard deviations of 1 and 5 output pixels inside that mask. These are angular filters. Their physical width in longitude varies with latitude.

| Variant | Mean zlib KiB | Global error | Partial error | Regional error |
| --- | ---: | ---: | ---: | ---: |
| Original compact prototype | 157 | 6.16 | 10.14 | 6.23 |
| Revised detail, same inputs | 157 | 5.11 | 7.74 | 4.71 |
| Revised detail and regional band | 234 | 2.43 | 4.11 | 2.05 |
| Revised detail, all conditions at 720 by 360, 8-bit | 1541 | 2.74 | 4.57 | 2.28 |

The regional case includes edge pre-emphasis and gentler contrast calibration. The full 8-bit case uses the simpler base reconstruction. The regional case retained about 75% of the reference fine-scale RMS contrast inside partial cover on the 1440 by 720 grid. This figure says nothing about local sharpness. The hardware and WARP mean absolute differences stayed below 0.00021 on a 0–1 scale across all 42 global comparisons. These results measure agreement only.

## Flight views and visual checks

The optional local experiment uses the September 2017 compact conditions and regional band. Run it on a hardware D3D11 device after evaluation. The adapter substitutes a weather provider in a temporary copy of the shader at compile time. It runs the flight density, direct sunlight, volume integration and spatial resolve at full resolution. It uses a flat ocean background, fixed illumination and 160 march steps as an upper bound. It omits scene geometry, temporal history and the separate sun map. This is an offline quality check. The runtime preview samples global maps directly. Its frame costs need separate measurement.

Under `.build/weather/2017-09-08T12/local/` inspect the broken cloud, stable deck, growing cumulus, straight-down, overcast and Cape Canaveral region views. Each has a 1920 by 1080 and 3840 by 2160 PNG rendered with the local weather cache. The overview is for navigation. The crown crop is an unscaled excerpt from the 4K frame.

For each camera, `quality.json` compares 1080p to a two-by-two average of the 4K image. The detail correlation uses a difference of Gaussian filters at 1 and 4 pixels over visible cloud. It checks whether detail stays in place as sampling density changes. Rim contrast uses the same band on pixels with 10–90% opacity. Interior contrast uses areas where local mean opacity exceeds 94%. The thresholds in tests/weather.py guard against regressions on these fixed views. This cannot establish realism or rule out a repeatable artifact.

## Timing the local cache

The optional `--bench` run writes `benchmark.json` beside the snapshot's conditions. Each camera alternates direct evaluation and the GPU cache in an ABBA sequence. Discard four warm-up trials. Take the median of eight GPU timestamp intervals per mode, excluding invalid clock intervals. The interval includes the full cache bake where applicable, the volumetric draw and spatial resolve. Shader compilation, resource allocation, readback and waits are excluded. The last two frames are compared in RGBA8. RGB errors are fractions of full scale.

Example native 1920 by 1080 offline measurements on an RTX 2070 SUPER, with the same 160-step limit in both modes

| View | Direct ms | Cached ms | GPU time saved |
| --- | ---: | ---: | ---: |
| Broken | 97.4 | 84.7 | 13.1% |
| Stable deck | 193.2 | 161.2 | 16.5% |
| Growing | 143.3 | 127.7 | 10.9% |
| Straight down | 167.3 | 141.6 | 15.3% |
| Overcast | 197.4 | 163.1 | 17.4% |
| Cape | 134.1 | 113.4 | 15.5% |
| Below deck | 154.8 | 119.6 | 22.7% |

The largest mean absolute RGB difference across these views was 0.14% of full scale. Inspect edges as well as the mean. The numbers isolate two implementations of the same experimental weather provider. The shipping game uses a different provider and default sampling budget. The results cannot be converted into an expected increase in KSP frame rate.

## Data provenance

The seasonal atlas uses modified Copernicus Climate Change Service ERA5 information from the [WeatherBench 2 archive](https://weatherbench2.readthedocs.io/en/latest/data-guide.html#era5-climatology). See [the specific daily climatology metadata](https://storage.googleapis.com/weatherbench2/datasets/era5-daily-climatology/1990-2017-daily_clim_daily_mean_61_dw_240x121_equiangular_with_poles_conservative.zarr/.zmetadata). The input covers 1990–2017 with a 61-day window. The builder groups day-of-year bins into months, averages adjacent nodes onto cell centres, averages scalar polar rows around each pole and quantizes eight channels. The European Commission and ECMWF are not responsible for this use. The atlas, source data and previews remain outside the source and game archives.

The probe uses modified Copernicus Climate Change Service information from Hersbach et al., [ERA5 hourly data on single levels](https://doi.org/10.24381/cds.adbb2d47), accessed via [ARCO ERA5](https://github.com/google-research/arco-era5). The European Commission and ECMWF are not responsible for this use. Fetch records a SHA-256 hash of each decoded field. The workflow centers grid nodes, takes area-weighted means and quantizes the results. It withholds total cover from both encoders. Overlap is estimated from three cloud layers of the same reanalysis, so this experiment measures reconstruction fidelity and cannot validate a weather forecast.

Surface data come from [NOAA NCEI ISD](https://www.ncei.noaa.gov/products/land-based-station/integrated-surface-database). See the [ISD format](https://www.ncei.noaa.gov/pub/data/noaa/ISH-DVD2012/ish-format-document.pdf) for ceiling codes. Check data terms and attribution before redistributing derived products.
