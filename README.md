# Al-Sloppy Volumetric Clouds (asvc)

<img src="./preview.gif" alt="preview-gif" width="1024">

An open-source project that adds volumetric clouds and other visual-only features for Kerbal Space Program (KSP). Supports both stock and RO/RP-1 suite with no EVE, Scatterer, Kopernicus or RSS dependency.

## Key features

- Volumetric rendering in flight, with cloud shadows, sun shafts, and illumination from the planet below.
- Procedural cloud generation calibrated on [ERA5 climate dataset](https://cds.climate.copernicus.eu/datasets/reanalysis-era5-single-levels?tab=overview).
- A separate orbital rendering mode for distant views and the main menu.
- Independent flight and map resolution settings. Both default to full resolution. A divisor of `2` halves the width and height of the cloud pass.
- In-game settings via the **SLOP** toolbar button. **Reload config** saves and applies edits. **Alt+C** toggles clouds.

## Installation

ASVC runs on **64-bit Windows with Direct3D 11**. Choose one of three ways to install it.

Option A. Download from [Releases](../../releases).
Option B. Download or clone the repository. Extract the archive, merge the `GameData` folder with the one within your KSP installation.

## Compatibility

- [x] Stock KSP (Kerbin)
- [x] Real Solar System (Earth), including RO/RP-1 installs
- [ ] Sol (planned)

The stock installation works without EVE, Scatterer, Kopernicus, or RSS. On RSS installs, the bundled ModuleManager patch selects the Earth profile.

## Further reading

The [technical note](docs/technical-note.md) covers building from source, procedural cloud rendering, and the experimental ERA5-based weather model for RSS Earth.
