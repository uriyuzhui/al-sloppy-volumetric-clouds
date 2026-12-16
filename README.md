# Al Sloppy Volumetric Clouds (asvc) 0.1.0 · Kerbin and RSS Earth preview

Al Sloppy Volumetric Clouds (asvc) is an independent volumetric cloud renderer for Kerbal Space Program 1.12.5 on Windows x64 and Direct3D 11. The default profile targets stock-size Kerbin. A separate profile targets Real Solar System Earth. It has no EVE, Scatterer, ModuleManager, Kopernicus or RSS dependency.

## Downloads

Get **asvc-win64.zip** from [GitHub Releases](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/releases). It includes the complete GameData folder. The source tree only includes the shader and profile under GameData. Building generates the plugins and noise volume.

Compare the output of `Get-FileHash .\asvc-win64.zip` against the release's `SHA256SUMS.txt`. For development, download **asvc-source.zip** or clone this repository.

## RSS Earth

Use **asvc-rss-win64.zip** for a full-size Real Solar System installation. Install one package per game instance. Both packages use the same plugin and shader. The RSS package installs `profiles/rss.cfg` as `GameData/AlSloppyVolumetricClouds/PluginData/home.cfg`. Back up local edits before switching profiles.

The Earth preset places clouds between 1,350 and 6,900 metres with 16 m/s drift, 96 samples and full-resolution map rendering. It leaves atmospheric haze to Scatterer. The shader scales weather patterns with body radius independently of the small cloud details. Existing EVE or RSSVE cloud layers remain visible and can overlap ASVC. Use **Alt+C** to compare.

Build both ZIPs with the normal build command. To install the Earth preset from source, add `--rss --install --ksp "D:\Games\KSP-RSS"`, substituting your game path. Include `--rss` on subsequent installs to keep the Earth preset. Use `dist/GameData` for Kerbin and `dist/rss/GameData` for Earth.

## Play

1. Close KSP. Extract the contents of your chosen ZIP beside `KSP_x64.exe`. The managed plugin should be at `GameData/AlSloppyVolumetricClouds/Plugins/asvc.dll`.
2. Start a sandbox, visit the launchpad and look toward the horizon. Press **Alt+C** to toggle the effect. The main menu and editors do not show the clouds.
3. Check map view with **M**. The sky at the space center can be hard to see at the default downward angle. Weather varies across the globe and with game time.

To uninstall, close KSP and remove just `GameData/AlSloppyVolumetricClouds`. The plugin has no save data. Keep a copy of any custom settings before installing a new build.

## Tune the sky

Edit `GameData/AlSloppyVolumetricClouds/PluginData/home.cfg`. The game checks this file and the HLSL once per second. An invalid edit leaves the previous settings or shader in place. Consult the lines beginning with `[asvc]` in the game log. Save again after fixing the file. Restart for any binary or noise volume change.

| Parameter | Default | Effect |
| --- | --- | --- |
| base / top | 1550 / 5550 | Bounds in metres above sea level. Local cloud tops vary with weather. |
| wind | 12 | Equatorial drift in metres per second. Zero freezes the pattern. |
| coverage | 0.45 | Regional humidity bias from 0 to 1. Try 0.32 for broken skies or 0.62 for overcast. |
| extinction | 0.0026 | Attenuation per metre of dense cloud. |
| scale | 1 | Horizontal feature size multiplier. Also affects detail sampling and cirrus height. |
| shadows / haze | 0.38 / 0.85 | Ground shadow strength and lower-atmosphere haze from 0 to 1. |
| divisor / mapDivisor | 2 / 1 | Divide image width and height separately. Increase these to reduce GPU cost. |
| steps | 80 | Maximum samples on a viewing ray. Try 56 on slower hardware or 120 for stills. |
| flipY | 0 | Automatic orientation. If clouds appear below the horizon, try -1 for deferred or 1 for direct rendering. Use an ASCII minus sign in the file. |
| diagnostics | 0 | 1 shows opacity, 2 shows depth, 3 shows shadows and 4 shows ray direction. |
| stage | 0 | Camera event. 0 after forward alpha, 1 before image effects, 2 after everything, 3 after skybox. |

## Build and test

Use 64-bit Python 3.12 on Windows with the .NET Framework 4.x C# compiler and a local KSP installation. Run from the source directory.

```powershell
python -m pip install --target .build/deps -r requirements.txt
python build.py --ksp "C:\Kerbal Space Program" --test
python build.py --ksp "C:\Kerbal Space Program" --install
```

The default path is the one shown above. The build reads the KSP and Unity reference assemblies from `KSP_x64_Data/Managed`. It builds the native library with Zig's MinGW toolchain, compiles the managed bridge, bakes the volume and validates all shader entry points through D3DCompiler 47. Output goes into `dist`. Only `--install` writes into KSP. For hot reload after a build, use `python build.py --assets-only --install`. This also restores the source copy of the configuration.

The optional `--test` runs the actual renderer on a hardware D3D11 device against synthetic depth and background buffers. It checks state restoration, image variation, preserved alpha and close foreground occlusion. Inspect `.build/view0.png` through `view6.png` for ground, mid-layer, above-layer, low orbit, distant planet, sunset and a foreground depth plane. Views 7 through 10 cover RSS Earth at the surface, at 11 km, in low orbit and in scaled space. View 11 places the camera among Kerbin clouds in low sunlight. Views 12 and 13 reverse the sun over the same dense bank with ground shadows disabled to test directional cloud shading. These images use flat test backgrounds. In-game verification still matters.

## Rendering and scope

- `tools/bake.py` generates periodic smooth fields and cellular distances in a seeded 128³ RGBA volume. All weather is procedural.
- `src/asvc.cs` finds the home body and sun, converts camera coordinates into the rotating body frame and applies wind from universal time. Radius, position and scaled-space conversion come from the running game.
- `native/renderer.cpp` copies scene depth and draws on the render thread. A D3D11 deferred context isolates the passes from Unity's graphics state. The native library uses a `.d3d11` extension to avoid managed assembly and asset loaders.
- `asvc.hlsl` intersects camera rays with a spherical cloud shell, integrates density, estimates optical depth toward the sun and reconstructs the result with depth-weighted filtering. The higher ice veil uses a thin sheet. At large distances, a filtered coverage estimate replaces individual puffs. Ground shadows darken visible pixels.

Tested on stock-size Kerbin with Deferred and Parallax Continued. Other graphics stacks, transparent effects, alternate cameras and MSAA can change depth or target orientation. Some softness and shimmer remain around thin edges and grazing angles. The renderer has no precipitation, temporal reprojection, physical weather simulation or eclipse model. No compatibility claim is made for other cloud or atmosphere mods.

For another body, start by separating the home profile from body selection and scheduling a visible shell per body. Only the home body is selected now and rendering stops beyond 60 body radii.

See `NOTICE.md` for provenance and `LICENSE` for the project license.
