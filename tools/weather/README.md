# ASVC weather probe

This offline experiment checks the [weather design](../../docs/weather.md) before game integration. It requires Windows x64, D3D11 feature level 11 or higher and the Python build dependencies. The probe can compile without a KSP installation. Only the two fetch scripts need network access. From the repository root with Python 3.12, run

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

## Generated files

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

The optional local experiment uses the September 2017 compact conditions and regional band. Run it on a hardware D3D11 device after evaluation. The adapter substitutes a weather provider in a temporary copy of the shader at compile time. It runs the flight density, direct sunlight, volume integration and spatial resolve at full resolution. It uses a flat ocean background, fixed illumination and 160 march steps as an upper bound. It omits scene geometry, temporal history and the separate sun map. This is an offline quality check. Runtime integration and frame costs are still open.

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

The probe uses modified Copernicus Climate Change Service information from Hersbach et al., [ERA5 hourly data on single levels](https://doi.org/10.24381/cds.adbb2d47), accessed via [ARCO ERA5](https://github.com/google-research/arco-era5). The European Commission and ECMWF are not responsible for this use. Fetch records a SHA-256 hash of each decoded field. The workflow centers grid nodes, takes area-weighted means and quantizes the results. It withholds total cover from both encoders. Overlap is estimated from three cloud layers of the same reanalysis, so this experiment measures reconstruction fidelity and cannot validate a weather forecast.

Surface data come from [NOAA NCEI ISD](https://www.ncei.noaa.gov/products/land-based-station/integrated-surface-database). See the [ISD format](https://www.ncei.noaa.gov/pub/data/noaa/ISH-DVD2012/ish-format-document.pdf) for ceiling codes. Check data terms and attribution before redistributing derived products.
