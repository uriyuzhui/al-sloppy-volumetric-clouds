# Al-Sloppy Volumetric Clouds (asvc)

<img src="https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/raw/main/preview.gif" alt="preview-gif" width="1024">

An open-source project that adds volumetric clouds and other visual effects to Kerbal Space Program (KSP). Supports both stock and RO/RP-1 installs.

## Key features

- Volumetric rendering in flight, with cloud shadows, sun shafts, and illumination from the planet below.
- Global weather from a bundled year of [ERA5 data](https://cds.climate.copernicus.eu/datasets/reanalysis-era5-single-levels?tab=overview), with procedural cloud detail.
- A separate orbital rendering mode for distant views and the main menu.
- Independent flight and map resolution settings. Flight defaults to half width and height (divisor `2`, 32 steps). Map view stays at full resolution.
- On Kerbin or RSS Earth, open **SLOP** and enable **Show regional cloud cover**. The temporary map estimates visible sky cover. Dark = clear, blue = few, green = scattered, orange = broken and white = overcast. Switch it off to resume normal rendering. These are model categories, not observed airport reports.
- Open **SLOP** on the toolbar. Select **NONE** to turn clouds off or any other quality preset to turn them on.

## Installation

ASVC runs on **64-bit Windows with Direct3D 11**. Close KSP before installing.

Install ASVC through CKAN once listed, or download the **asvc release ZIP** from [Releases](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/releases) and merge its `GameData` into your KSP folder. This single package includes the renderer and weather. GitHub source downloads omit the weather archive.

**First launch** can take several extra minutes. When KSP shows **ASVC - Compiling shaders**, the counter tracks shader passes. Some passes take much longer than others. ASVC caches the results in `PluginData/shader_cache` and reuses them until the shaders or their compile settings change.

On first launch ASVC creates `GameData/AlSloppyVolumetricClouds/PluginData/settings.cfg` from `settings.cfg.default`. It imports edits from legacy `home.cfg` and `rss.cfg`, comparing each with its old `_default.cfg` when available. Shared values and BALANCED quality come from the active planet. Keep a backup of old files when upgrading.

Updates replace the template and leave your settings alone. New fields inherit template values. To reset, close KSP and copy the template over `settings.cfg`.

## Compatibility

ASVC is tested on KSP 1.12.5. Starting with ASVC 0.1.2, the version file allows KSP 1.12.0 through 1.13.99. **KSP Retooled (1.13.x) is untested.**

- [x] Stock KSP (Kerbin)
- [x] Real Solar System (Earth), including RO/RP-1 installs
- [ ] Sol (planned)

The stock installation works without EVE, Scatterer, Kopernicus, or RSS. On RSS installs, the bundled ModuleManager patch selects the Earth profile.

With EVE Redux and BoulderCo on stock Kerbin, ModuleManager removes BoulderCo’s Kerbin clouds and their shadow at startup. City lights, eclipses and clouds on other bodies remain. Selecting **NONE** turns off ASVC clouds without restoring BoulderCo’s Kerbin layer.

## High-quality screenshots

Open **SLOP**, enable **High-quality F1 screenshot**, then close the panel. Press **F1** or your remapped KSP screenshot key. KSP saves the picture as usual, including Historian’s overlay when enabled. The toggle starts off each session and never writes to your settings.

Expect a brief pause for that frame. ASVC renders clouds at full resolution. Flight uses 160 camera steps, up to 32 direct sunlight probes and at most 1.2% remaining transmission before stopping. Map and orbital views use their existing full-resolution shell renderer. Your usual settings resume on the next render, even when paused.

## Quality presets

Choose a preset in **SLOP** to preview it immediately. **Apply (Reload)** saves starred edits and reads the latest settings from disk. **Discard edits** restores the last applied values. Preset names are case-insensitive. Each editable preset keeps its own settings.

| Preset | Flight divisor | Map divisor | Steps | Sunlight probes | Transmission cutoff | Warp divisors |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| ULTRA | 1 | 1 | 160 | 32 | 0.012 | 1, 1, 1, 2, 4, 8 |
| HIGH | 1 | 1 | 64 | 12 | 0.02 | 1, 1, 1, 4, 8, 16 |
| BALANCED (default) | 2 | 1 | 32 | 8 | 0.03 | 1, 1, 1, 4, 8, 16 |
| FAST | 3 | 2 | 24 | 3 | 0.04 | 1, 2, 4, 8, 16, 32 |
| CUSTOM | 4 | 4 | 16 | 1 | 0.1 | 1, 4, 8, 16, 32, 32 |

ULTRA starts at F1 quality. High-quality F1 keeps its fixed sampling settings and uses the current orbital weather textures. ULTRA accepts 1–32 sunlight probes. At 32, ASVC bypasses frame history and cached lighting, which can be very slow. Other presets accept 1–15 probes. CUSTOM starts at minimum quality for experimenting. NONE turns off clouds, including for screenshots.

Larger divisors reduce the number of rendered pixels on both axes. More flight steps can smooth edges. Fewer sunlight probes can miss long shadows near sunrise or sunset. Higher transmission cutoffs save work in dense clouds and can change brightness.

## Weather and orbital detail

The included `PluginData/Weather/era5_1962_1963.asvr` contains 1,460 six-hourly snapshots in a 365-day loop. Kerbin uses the same weather as Earth with a longitude offset. To switch datasets, put an ASVR v2 archive in the same folder, set `weatherFile` to its filename and restart KSP. A legacy ASVR v2 `PluginData/earth.bin` can stand in for a missing default archive. If the selected weather is unavailable, ASVC reports an error and leaves clouds off.

`weatherOffsetLongitude` adds degrees east to sampled longitude (Kerbin +174, Earth 0). `weatherSpeed` sets weather seconds per game second. Zero freezes the weather. `cloudLowAltitude`, `cloudMidAltitude` and `cloudHighAltitude` set increasing orbital layer heights in metres. Flight uses the archive's local cloud base and top estimates.

`horizonFade` sets the maximum fraction of cloud opacity removed near the flight horizon. The default of `0.61` leaves 39% at maximum fade. Use `0` to keep all cloud opacity or `1` for full fade. Surface shadows fade separately. On RSS, `horizonScattering = 1` adds a sky band and softens distant clouds according to how much air lies between them and the camera. Set it to `0` to compare with Scatterer alone.

Under **EARTH**, `lowAltitudeOpticalDepth` controls that cloud haze below 4 km. The default of `0.5` uses half the estimated optical depth. Use `0` for clear silhouettes or `1` for full attenuation. The effect gradually returns to full strength by 9.5 km. Use **Apply (Reload)** to try changes during flight.

`overcastClosure` sets how strongly stable low decks fill gaps in flight. The default is `0` on both planets. Dense banks still join naturally. Increase it toward `1` for a more continuous sheet. Use **Apply (Reload)** after editing. The setting leaves the orbital coverage maps unchanged.

Under **QUALITY**, each preset's `warpDivisors` sets the orbital cloud texture resolution at 10×, 100×, 1,000×, 10,000×, 100,000× and 1,000,000× or higher. Each value applies up to the next threshold. Below 10× the texture stays at full resolution. Use 1, 2, 4, 8, 16 or 32 to divide both dimensions of the 8192×4096 weather map. Larger divisors save GPU time and soften fine detail. An older shared list in **ORBIT DETAIL** applies to BALANCED until you save a list for that preset.

Orbital detail transitions use metres per display pixel at the cloud layer or ground. Zoom, viewing angle and display resolution affect the transition altitude. Each row gives a pair of keys, such as `cloud30Start` and `cloud30End`. Keep Start below End. Lower thresholds soften detail sooner. Wider intervals give a more gradual transition.

| Key prefix | Start | End | What changes |
| --- | ---: | ---: | --- |
| cloud30 | 470 | 810 | Filter 30 km coverage to mip 1 |
| cloud30Far | 1590 | 2270 | Filter 30 km coverage to mip 2 |
| cloud84 | 1350 | 1950 | Filter 84 km coverage to mip 1 |
| lighting30 | 320 | 620 | Filter 30 km lighting relief |
| lighting84 | 790 | 1280 | Filter 84 km lighting relief |
| relief | 470 | 1250 | Fade 30 km lighting relief out |
| shadow | 640 | 1410 | Blend refined shadow edges back to the weather atlas |
| lowShadow | 680 | 1480 | Fade out individual low-cloud shadow refinement |


Storm candidates use a nominal 50 km grid on Kerbin and 100 km on Earth. Weather, cell development and position within the grid determine which towers appear and their individual sizes. These distances are approximate spacings, with no fixed minimum between visible towers.

## Further reading

The [technical note](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/blob/main/docs/technical-note.md) covers building from source, procedural cloud rendering, and the development of the weather model. For local `.build/` setup and running the offscreen test suite, see [docs/development.md](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/blob/main/docs/development.md).
