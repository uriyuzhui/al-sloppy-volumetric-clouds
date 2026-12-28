# Al-Sloppy Volumetric Clouds (asvc)

<img src="https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/raw/main/preview.gif" alt="preview-gif" width="1024">

An open-source project that adds volumetric clouds and other visual effects to Kerbal Space Program (KSP). Supports both stock and RO/RP-1 installs.

*The disclaimer is in the name, but you are more likely to be impressed when expectation is low.*

## Key features

- Volumetric clouds with dynamic shapes and movements
- Real global weather based on historical [ERA5 data](https://cds.climate.copernicus.eu/datasets/reanalysis-era5-single-levels?tab=overview) with procedural cloud details
- Zero dependency on other mods
- Optimized for a balance of visuals and frame-rate

## Installation

ASVC runs on **64-bit Windows with Direct3D 11**. Close KSP before installing.

Install ASVC through CKAN once listed, or download the **asvc release ZIP** from [Releases](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/releases) and merge its `GameData` into your KSP folder. This single package includes the renderer and weather. GitHub source downloads omit the weather archive.

**First launch** can take several extra minutes. When KSP shows **ASVC - Compiling shaders**, the counter tracks shader passes. Some passes take much longer than others. ASVC caches the results in `PluginData/shader_cache` and reuses them until the shaders or their compile settings change.

## Compatibility

ASVC is tested on KSP 1.12.5. 

- [x] Stock KSP (Kerbin)
- [x] Real Solar System (Earth), including RO/RP-1 installs
- [ ] Sol (planned)

The stock installation works without EVE, Scatterer, Kopernicus, or RSS. On RSS installs, the bundled ModuleManager patch selects the Earth profile.

## Changelog

ASVC is still under development.

- v0.1.2: add ERA5 replay backend
