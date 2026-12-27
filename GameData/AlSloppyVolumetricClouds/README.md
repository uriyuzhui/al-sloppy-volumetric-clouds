# Al-Sloppy Volumetric Clouds (asvc)

<img src="https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/raw/main/preview.gif" alt="preview-gif" width="1024">

An open-source project that adds volumetric clouds and other visual effects to Kerbal Space Program (KSP). Supports both stock and RO/RP-1 installs.

## Key features

- Volumetric rendering in flight, with cloud shadows, sun shafts, and illumination from the planet below.
- Procedural cloud generation calibrated on [ERA5 climate dataset](https://cds.climate.copernicus.eu/datasets/reanalysis-era5-single-levels?tab=overview).
- A separate orbital rendering mode for distant views and the main menu.
- Independent flight and map resolution settings. Flight defaults to half width and height (divisor `2`, 32 steps). Map view stays at full resolution.
- With ERA5 replay active on Kerbin or RSS Earth, open **SLOP** and enable **Show regional cloud cover**. The temporary map estimates visible sky cover. Dark = clear, blue = few, green = scattered, orange = broken and white = overcast. Switch it off to resume normal rendering. These are model categories, not observed airport reports.
- In-game settings via the **SLOP** toolbar button. **Reload config** saves and applies edits. **Alt+C** toggles clouds. To restore defaults with KSP closed, copy `PluginData/home_default.cfg` over `home.cfg` or `PluginData/rss_default.cfg` over `rss.cfg` in the same folder.

## Installation

ASVC runs on **64-bit Windows with Direct3D 11**. Close KSP before installing.

- **Release** — Download from [Releases](../../releases) and extract it.
- **Repository** — Clone the repository or extract GitHub’s repository ZIP. The included `GameData` folder is ready to use.

Merge `GameData` into your KSP folder. Check that `GameData/AlSloppyVolumetricClouds/Plugins/asvc.dll` is present.

## Compatibility

ASVC is tested on KSP 1.12.5. Starting with ASVC 0.1.2, the version file allows KSP 1.12.0 through 1.13.99. **KSP Retooled (1.13.x) is untested.**

- [x] Stock KSP (Kerbin)
- [x] Real Solar System (Earth), including RO/RP-1 installs
- [ ] Sol (planned)

The stock installation works without EVE, Scatterer, Kopernicus, or RSS. On RSS installs, the bundled ModuleManager patch selects the Earth profile.

## High-quality screenshots

Open **SLOP**, enable **High-quality F1 screenshot**, then close the panel. Press **F1** or your remapped KSP screenshot key. KSP saves the picture as usual, including Historian’s overlay when enabled. The toggle starts off each session and never writes to your profiles.

Expect a brief pause for that frame. ASVC renders clouds at full resolution. Flight uses 160 camera steps, up to 32 direct sunlight probes and at most 1.2% remaining transmission before stopping. Map and orbital views use their existing full-resolution shell renderer. Your usual settings resume on the next render, even when paused.

## Flight quality controls

Edit the active profile or open **SLOP** and press **Reload config** after changing the values. Both settings apply in flight on Kerbin and Earth, including procedural weather.

- `sunlightProbes` sets the maximum number of direct sunlight samples per lighting calculation (integer 1–15, default 8). Short paths can miss shadows from distant clouds near sunrise and sunset. The shared lighting volume keeps all 15 samples.
- `cameraTermination` stops the camera ray when the fraction of light still passing through the cloud falls below this value (0.001–0.1, default 0.03 for 3%). Above 0.012 the renderer estimates the remaining contribution from the last lit sample. Higher settings can change the brightness of dense clouds.

For the previous lighting and camera limits, set `sunlightProbes = 15` and `cameraTermination = 0.012`.

## Optional ERA5 replay

Stock Kerbin and RSS Earth can share one ASVR v2 stream. Copy it to `GameData/AlSloppyVolumetricClouds/PluginData/earth.bin`, set `earthWeather = 1` in the active profile and restart KSP. The standard ZIP omits the stream. Kerbin automatically uses it when present and falls back to procedural clouds when absent. RSS uses `rss.cfg`, stock uses `home.cfg`.

The replay projects Earth weather onto Kerbin. It does not simulate Kerbin’s coastlines. `weatherLongitude` adds degrees east to the sampled longitude (Kerbin +174, Earth 0). `replaySpeed` sets replay seconds per game second (1 by default, 0 freezes the weather clock). `replayLow`, `replayMid` and `replayHigh` specify increasing orbital deck heights in metres. RSS defaults to 2,500 / 6,500 / 12,500 m to align the orbital layers with flight. Flight uses the packed low cloud base and top estimates. Legacy procedural overrides are optional and omitted from the shipped profiles. Without a replay file, the fallback uses built-in defaults for each planet. The renderer still uses planet-specific integration bounds and a storm ceiling. Replay settings can be edited in the profile and applied with **Reload config**.

`horizonFade` sets the maximum fraction of cloud opacity removed near the flight horizon. The default of `0.61` leaves 39% at maximum fade. Use `0` to keep all cloud opacity or `1` for full fade. Surface shadows fade separately. On RSS, `horizonScattering = 1` adds an atmospheric band based on altitude and sun direction. Set it to `0` to compare with Scatterer alone. Both controls work with **Reload config**.

`overcastClosure` sets how strongly stable low decks fill gaps in replay flight. The default is `0.6` on both planets. Try `0` for more openings or `1` for a denser sheet. Use **Reload config** after editing. The setting leaves the orbital coverage maps unchanged.

**Replay orbit detail** uses the Balanced preset when a profile omits these keys. The finest per-pixel orbital noise is now 30 km. This reduces speckle and shading work, though some small gaps in cloud banks close up. The weather atlas and flight detail are separate.

Each row below represents two keys. For example, edit `orbitMip30Start` and `orbitMip30End` in the toolbar or the active profile and use **Reload config**. Values are metres per pixel at the sampled surface, so a change in field of view or render resolution also shifts the apparent transition altitude. Use 0–100000 with Start strictly below End. Lower both values to filter sooner or widen the interval for a more gradual change.

| Key prefix | Start | End | What changes |
| --- | ---: | ---: | --- |
| orbitMip30 | 470 | 810 | Filter 30 km coverage to mip 1 |
| orbitMip30Far | 1590 | 2270 | Filter 30 km coverage to mip 2 |
| orbitMip84 | 1350 | 1950 | Filter 84 km coverage to mip 1 |
| orbitLightMip30 | 320 | 620 | Filter 30 km lighting relief |
| orbitLightMip84 | 790 | 1280 | Filter 84 km lighting relief |
| orbitRelief | 470 | 1250 | Fade 30 km lighting relief out |
| orbitShadow | 640 | 1410 | Blend refined shadow edges back to the weather atlas |
| orbitLowShadow | 680 | 1480 | Fade out individual low-cloud shadow refinement |


Replay storm candidates use a nominal 50 km grid on Kerbin and 100 km on Earth. Weather, cell development and position within the grid determine which towers appear and their individual sizes. These distances are approximate spacings, with no fixed minimum between visible towers.

## Further reading

The [technical note](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/blob/main/docs/technical-note.md) covers building from source, procedural cloud rendering, and the experimental ERA5-based weather model for RSS Earth. For local `.build/` setup and running the offscreen test suite, see [docs/development.md](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/blob/main/docs/development.md).
