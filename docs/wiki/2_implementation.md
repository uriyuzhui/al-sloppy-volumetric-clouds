# Implementation

ASVC reconstructs a continuous cloud field from six-hourly ERA5 reanalysis. The orbital renderer and the local volume share the same regional cloud masks.

[![Wireframe grids above matching North Atlantic samples show the transition from ERA5 to the annual replay and orbital atlas, followed by orbit and flight renders.](weather-pipeline.svg)](weather-pipeline.svg)

*Figure 1. Width × height × channels.* The first three samples cover 76°W–0°, 16°N–64°N on 1 January 1963 at 00:00 UTC. The first two combine low, middle and high cover on the same scale. The third shows the shaded atlas. The final views are offscreen renders.

## ERA5 inputs

The annual replay uses 21 meteorological fields from 1962–63. Dimensions group fields with the same grid across files.

| Source grid | Fields |
| --- | --- |
| 1440 × 721 · 11 fields | Low, middle and high cloud cover, column cloud liquid water and ice, cloud base and boundary layer heights, convective available potential energy (CAPE), large-scale and convective precipitation, 2 m dew point |
| 128 × 64 · 10 fields | Eastward and northward winds at 10 m, 850 hPa and 250 hPa, 2 m temperature, mean sea-level pressure, 250 hPa temperature and specific humidity |

## Annual replay

ASVC resamples these fields, estimates cloud structure and motion, and blends a 30-day overlap to form a 365-day loop. Each of the **1,460 snapshots** contains seven four-channel maps. The two largest maps account for the eight channels in Figure 1. The archive also stores cyclone tracks.

| Map | Grid | Channels in RGBA order |
| --- | --- | --- |
| Layers | 360 × 180 | Low, middle and high cover, liquid water |
| Regime | 360 × 180 | Closed cells, open cells, cloud streets, mid-level convection |
| State | 180 × 90 | Cloud ice, CAPE, eastward and northward winds at 850 hPa |
| Vertical structure | 180 × 90 | Low cloud base, low cloud top, layer connectivity, cirrus weight |
| Auxiliary | 180 × 90 | Eastward and northward winds at 250 hPa, moisture index, large-scale precipitation |
| Optical flow | 180 × 90 | Low-cloud Δx and Δy, high-cloud Δx and Δy |
| Thermodynamics | 90 × 45 | 2 m temperature, 250 hPa relative humidity and temperature, pressure anomaly |

## From snapshots to rendered frames

**Six hours to 15 minutes.** ASVC estimates how low and high cloud patterns move between snapshots. Wind constrains uncertain motion estimates. For each quarter hour, the GPU aligns both snapshots to the target time, blends their fields and adds procedural detail. The resulting atlas stores low, middle and high opacity in RGB and cloud-top relief in alpha.

**15 minutes to display time.** The GPU uses layer velocities to align two adjacent atlases. At 02:05, it moves the 02:00 patterns forward five minutes and the 02:15 patterns back ten minutes. With both atlases ready, their respective weights are ⅔ and ⅓.

**Orbit and flight.** Orbit projects the masks onto three curved layers. Flight filters them over a 12 km footprint. A clear patch suppresses the corresponding local layer. Cloud heights and 3D noise shape individual billows, while deep convection has separate controls.

## Ray marching and performance

- Each flight ray samples density and light with a default budget of 32 steps.
- Rays skip empty space and stop when little light remains. Nearby samples share cached lighting.
- By default, ASVC reuses earlier frames to reconstruct the full image from a half-width, half-height cloud buffer.

*Data source.* Contains modified Copernicus Climate Change Service information (2026). Hersbach et al., ERA5 [single levels](https://doi.org/10.24381/cds.adbb2d47) and [pressure levels](https://doi.org/10.24381/cds.bd0915c6), via ARCO-ERA5 and WeatherBench 2 ([CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)).

[Contents](0_introduction.md) · [Installation](1_installation.md)
