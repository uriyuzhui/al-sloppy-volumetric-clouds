# Installation

ASVC runs on **64-bit Windows with Direct3D 11** and has been tested on **KSP 1.12.5**. Stock Kerbin needs no other mods. On RSS, ModuleManager selects Earth automatically.

1. Close KSP. If you’re upgrading, back up your ASVC settings.
2. Download the **ASVC release ZIP** from [Releases](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/releases). GitHub’s source archives omit the weather data.
3. Extract the ZIP and merge its `GameData` folder into your KSP folder. Check for `GameData/AlSloppyVolumetricClouds/Plugins/asvc.dll`. If you see `GameData/GameData`, move the contents of the inner folder up one level.

## Weather replay

If the package includes weather, you’re ready to launch.

For releases with a separate weather download, place the ASVR v2 file under `GameData/AlSloppyVolumetricClouds/PluginData/Weather/`. Set `weatherFile` under `WEATHER` in `GameData/AlSloppyVolumetricClouds/PluginData/settings.cfg`, then restart KSP.

## Check your installation

Start a flight on Kerbin or Earth and open **SLOP** on the toolbar. Select **BALANCED** and look for `era5-replay` in the renderer status. Enable **Show regional cloud cover** to see the weather map, then switch it off to return to the clouds.

Select **NONE** to turn clouds off. Choose any other quality preset to turn them back on. **Apply (Reload)** saves your selection.

[Contents](0_introduction.md) · [Implementation →](2_implementation.md)
