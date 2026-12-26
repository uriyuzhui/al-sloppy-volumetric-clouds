# Al-Sloppy Volumetric Clouds (asvc)

<img src="https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/raw/main/preview.gif" alt="preview-gif" width="1024">

An open-source project that adds volumetric clouds and other visual-only features for Kerbal Space Program (KSP) 1.12.5. Supports both stock and RO/RP-1 suite with no EVE, Scatterer, Kopernicus or RSS dependency.

## Key features

- Volumetric rendering in flight, with cloud shadows, sun shafts, and illumination from the planet below.
- Procedural cloud generation calibrated on [ERA5 climate dataset](https://cds.climate.copernicus.eu/datasets/reanalysis-era5-single-levels?tab=overview).
- A separate orbital rendering mode for distant views and the main menu.
- Independent flight and map resolution settings. Flight defaults to half width and height (divisor `2`, 32 steps). Map view stays at full resolution.
- With RSS Earth replay active, open **SLOP** and enable **Show regional cloud cover**. The temporary map estimates visible sky cover. Dark = clear, blue = few, green = scattered, orange = broken and white = overcast. Switch it off to resume normal rendering. These are model categories, not observed airport reports.
- In-game settings via the **SLOP** toolbar button. **Reload config** saves and applies edits. **Alt+C** toggles clouds. To restore defaults with KSP closed, copy `PluginData/home_default.cfg` over `home.cfg` or `PluginData/rss_default.cfg` over `rss.cfg` in the same folder.

## Installation

ASVC runs on **64-bit Windows with Direct3D 11**. Close KSP before installing.

- **Release** — Download from [Releases](../../releases) and extract it.
- **Repository** — Clone the repository or extract GitHub’s repository ZIP. The included `GameData` folder is ready to use.

Merge `GameData` into your KSP folder. Check that `GameData/AlSloppyVolumetricClouds/Plugins/asvc.dll` is present.

## Compatibility

- [x] Stock KSP (Kerbin)
- [x] Real Solar System (Earth), including RO/RP-1 installs
- [ ] Sol (planned)

The stock installation works without EVE, Scatterer, Kopernicus, or RSS. On RSS installs, the bundled ModuleManager patch selects the Earth profile.

## Further reading

The [technical note](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/blob/main/docs/technical-note.md) covers building from source, procedural cloud rendering, and the experimental ERA5-based weather model for RSS Earth. For local `.build/` setup and running the offscreen test suite, see [docs/development.md](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/blob/main/docs/development.md).
