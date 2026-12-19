# Al Sloppy Volumetric Clouds (asvc) 0.1.0 · Kerbin and RSS Earth preview

Al Sloppy Volumetric Clouds (asvc) is an independent volumetric cloud renderer for Kerbal Space Program 1.12.5 on Windows x64 and Direct3D 11. The default profile targets stock-size Kerbin. A separate profile targets Real Solar System Earth. It has no EVE, Scatterer, ModuleManager, Kopernicus or RSS dependency.

## Downloads

Get **asvc-win64.zip** from [GitHub Releases](https://github.com/uriyuzhui/al-sloppy-volumetric-clouds/releases). It includes the complete GameData folder. The source tree includes the selector, Kerbin profile and shader under GameData and the Earth profile under `profiles`. Building generates the plugins and noise volume.

Compare the output of `Get-FileHash .\asvc-win64.zip` against the release's `SHA256SUMS.txt`. For development, download **asvc-source.zip** or clone this repository.

## RSS Earth

One package includes both profiles. ModuleManager patches `ASVC_SELECTION` in `Profile.cfg` to select Earth when RealSolarSystem is present. Without ModuleManager the default is Kerbin. Restart after changing the selector. Check KSP.log for `Selected profile`.

When upgrading from the old RSS package, back up your settings first. Move custom Earth settings from the old `PluginData/home.cfg` to `PluginData/rss.cfg` after installing.

The Earth preset uses reference heights of 1,350 and 6,900 metres with storm tops up to 12,500 metres, 16 m/s drift, 96 samples and full-resolution map rendering. It leaves atmospheric haze to Scatterer. The shader scales weather patterns with body radius independently of the small cloud details.

With RSS and Environmental Visual Enhancements installed, ModuleManager applies `AlSloppyVolumetricClouds/RSSVE.cfg` at startup. ASVC replaces RSSVE’s `EarthCloudsBase` object, including its 2D map and attached cloud particles. This prevents two cloud fields drifting across each other in flight and in the tracking station. Earth auroras, city lights, other planets and differently named cloud packs are untouched.

**Alt+C** toggles ASVC alone. To keep RSSVE’s Earth layer too, rename the ASVC patch to `RSSVE.cfg.disabled` and restart KSP. Reinstalling the package restores the patch. Removing ASVC also restores the original RSSVE sky on restart.

Use `dist/GameData` for either installation.

### Optional seasonal weather for developers

The normal release uses procedural weather. For a local RSS Earth preview, follow the [weather build guide](tools/weather/README.md#rss-renderer-preview) to generate the atlas and run `python build.py --earth-preview`. Use the separate `dist/earth-preview/GameData` folder. The preview enables `earthWeather = 1` in its own `PluginData/rss.cfg`. Set it to zero and restart to switch back. `weatherSeed` selects a repeatable sequence of systems. Game time drives the climate even with local wind set to zero. The climate replaces the global coverage setting.

Look for `Earth weather available` and then `weather earth` in KSP.log. A short `weather earth-preview` period is expected during startup and time jumps. Startup compiles additional shaders. If the atlas or generator is missing, the game logs a warning and keeps procedural weather.

## Play

1. Close KSP. Extract the contents of `asvc-win64.zip` beside `KSP_x64.exe`. The managed plugin should be at `GameData/AlSloppyVolumetricClouds/Plugins/asvc.dll`.
2. Start a sandbox, visit the launchpad and look toward the horizon. Press **Alt+C** to toggle the effect. The main menu uses orbital clouds on the rotating Kerbin or Earth globe. Editors are excluded.
3. Check map view with **M**. The sky at the space center can be hard to see at the default downward angle. Weather varies across the globe and with game time.

To uninstall, close KSP and remove just `GameData/AlSloppyVolumetricClouds`. The plugin has no save data. Keep a copy of any custom settings before installing a new build.

## Tune the sky

Edit `home.cfg` for Kerbin or `rss.cfg` for Earth under `GameData/AlSloppyVolumetricClouds/PluginData`. Open the cloud icon on the stock toolbar. **Alt+C** toggles clouds and is the only shortcut. **Reload config** saves starred panel edits and reads the current file. Use **Discard edits** first to keep only external edits. Config changes wait for Reload or the next launch. Shader files are still checked once per second. An invalid edit leaves the previous settings or shader in place. Consult the lines beginning with `[asvc]` in the game log. Save again after fixing the file. Restart for any binary or noise volume change.

| Parameter | Default | Effect |
| --- | --- | --- |
| base / top | 1550 / 5550 | Reference condensation height and top in metres above sea level. Local bases can reach the surface. Mid-level clouds can exceed top. |
| stormTop | 8950 | Maximum height of convective towers in metres. Set equal to top or omit to disable towers. |
| wind | 12 | Equatorial drift in metres per second. Zero freezes the pattern. |
| coverage | 0.45 | Regional humidity bias from 0 to 1. Try 0.32 for broken skies or 0.62 for overcast. |
| extinction | 0.0026 | Attenuation per metre of dense cloud. |
| scale | 1 | Horizontal feature size multiplier. Also affects detail sampling and cirrus height. |
| shadows / haze | 0.38 / 0.85 | Ground shadow strength and lower-atmosphere haze from 0 to 1. |
| sunShafts | 0.8 | Sunlight scattered through gaps below the cloud base, from 0 to 1. The RSS profile uses 0.45. |
| planetShine | 0.65 | Diffuse sunlight reflected from the surface onto cloud bases, from 0 to 1. |
| divisor / mapDivisor | 1 / 1 | Divide image width and height separately. Increase these to reduce GPU cost. |
| steps | 80 | Maximum primary steps per viewing ray. Long steps use multiple density samples. Nearby intervals get up to four samples at reduced resolution or eight at native resolution, with additional refinement on entering dense cloud. Try 56 on slower hardware or 120 for stills. |
| flipY | 0 | Automatic orientation. If clouds appear below the horizon, try -1 for deferred or 1 for direct rendering. Use an ASCII minus sign in the file. |
| diagnostics | 0 | 1 shows opacity, 2 shows depth, 3 shows shadows, 4 shows ray direction and 5 shows cloud density by longitude and altitude at the camera latitude. |
| menuClouds | 1 | Render the procedural orbital layer on the main menu globe. |
| restoreExhaust | 1 | Restore additive Waterfall emission over clouds in local flight. |
| stage | 0 | Camera event. 0 after forward alpha, 1 before image effects, 2 after everything, 3 after skybox, 4 force after forward alpha. |

## Orbital rendering

In flight the renderer crossfades from a 3D volume to two curved cloud layers. In the default profiles the transition runs from 40 to 70 km on Kerbin and 66 to 115.5 km on Earth. The map and Tracking Station always use the orbital path. The log reports `mode volume`, `mode transition` or `mode orbit`. Update the shader and native plugin together and restart KSP.

In low orbit the lower bank and high ice layer have separate heights and parallax. The lower bank uses local noise and estimates relief from a sunward sample. The terrain shadow follows the sun. Individual towers and their full self-shadowing are approximated. The renderer keeps local detail while the projected globe diameter exceeds 82% of the frame height and fades to the regional map below 40%. A separate footprint filter suppresses subpixel lobes, particularly at the limb. Zooming in can therefore restore detail at the same altitude.

At every resolution and divisor, procedural weather can trace one ray per 2×2 or 3×3 block of cloud pixels each frame and reconstruct the rest from the moving camera history. Fast camera changes and time jumps restore the full grid.

RSS with Scatterer can overwrite clouds drawn before forward alpha. The default late composite preserves cloud visibility. For the active vessel, ASVC draws enabled Waterfall/Additive meshes into a temporary buffer against the camera depth. The final pass restores the fraction of emission lost behind clouds. Look for `plume` in the rendering log when the buffer is bound. This path skips forward MSAA cameras, distortion, smoke, and other transparent effects. Set `restoreExhaust = 0` to disable it.

The title scene uses the main menu landscape camera and the active Kerbin or Earth mesh. The display globe uses procedural weather even with the Earth preview enabled. Look for `Menu globe` in the log. Set `menuClouds = 0` to disable this view.

While flight is paused, a stationary local view at any divisor reuses its settled cloud and shadow image after twelve unchanged frames. The log reports `history paused`. Foreground depth and the final blend still update each frame. While flight is paused, ASVC also asks Unity to render every second frame if no other render interval is set. This affects the whole paused view including the menu and is restored on resume or disable. Add `reducePausedRendering = 0` to the profile to keep the usual menu refresh rate. ASVC leaves the game frame limit and VSync settings alone.

The optional RSS Earth preview uses a GPU-generated atlas of low, middle and ice cloud patterns in orbit. Three curved shells give these layers independent parallax. The middle layer shades the low deck. At dawn and dusk, higher cloud tops stay lit longer and a sample toward the sun shades nearby slopes. In flight at any divisor, it spreads ray sampling over several frames when camera motion allows. The log reports the active spacing as `stride`. Setting `divisor = 1` reconstructs the native grid. This can be expensive at 4K. See [weather rendering](docs/weather.md#orbital-detail-and-flight-cost) for the sampling rules.

ASVC generates its own weather maps on the GPU. Two overlapping hemispheres keep the poles clear of longitude stretching. Two snapshots a game minute apart share the moving weather coordinates of the flight shader. Each 3072×1536 snapshot takes twelve rendered frames to build in strips. A 768×384 preview keeps up with time warp and covers the initial load. Texture detail can change as the full map becomes ready. The cache uses about 50 MiB including mipmaps. Native resolution draws directly to the camera. Lower resolutions add a reconstruction pass, so increasing `mapDivisor` can cost more on a distant globe.

## Sunlight and reflected light

A 256×256 map stores sunlight reaching sea level and three levels above it. The renderer blends between the levels so a high anvil can soften the contrast on a lower bank while sunlit crowns retain their bright edges. The renderer traces 24 samples along each light ray, including clouds outside the camera view. Below the bank it integrates sunlit and shaded air along the viewing ray up to terrain or nearby objects. Look toward the low sun through broken cloud to see [crepuscular rays](https://www.weather.gov/owlie/weird-weather).

The surface return uses a blue-gray average albedo, the local sun angle, nearby cloud shadows and an estimate of how much cloud lies beneath the sample. It lights exposed cloud bases. It does not read terrain colors or light spacecraft. The map covers 40 km times the profile scale. Both effects run in local daylight. To skip the extra pass, set both strengths to zero and disable towers by setting `stormTop` equal to `top`. RSS keeps them independent of Scatterer haze.

## Cloud patterns

A winding tropical convergence zone, dry subtropical regions and two wider midlatitude storm tracks bias the distribution. The bands follow the broad pattern in [NASA’s MODIS cloud observations](https://science.nasa.gov/earth/earth-observatory/cloudy-earth-85843/). Cyclonic curls strengthen and weaken at different times. Both local flight and orbital views use the same weather field.

The shader estimates the [lifting condensation level](https://romps.berkeley.edu/papers/16lcl.pdf) from synthetic temperature and dew point. It uses Bolton’s approximation for condensation temperature, a dry adiabatic pressure ratio and the hypsometric equation for height. A negative offset below sea level represents saturated air at the surface, so some low banks become fog. The renderer stops at terrain or sea level. It does not sample local ground temperature.

Above the base, a simplified [capping layer](https://www.weather.gov/source/zhu/ZHU_Training_Page/Miscellaneous/inversion/inversion.html) limits growth. Parcel temperature, stability and available moisture set the height where a rising parcel loses its temperature advantage. A separate [moist layer aloft](https://www.weather.gov/source/zhu/ZHU_Training_Page/convective_parameters/skewt/skewtinfo.html) can form above clear air or a lower bank. Storms share a local condensation base and their own growth cycle. These are synthetic profiles for rendering. They do not predict real weather or change flight physics.

A regional humidity field controls how much of the sky fills with cloud. A second field approximates the strength of a temperature inversion. Stable regions favor broad, low stratocumulus decks. In humid regions a shallow layer connects neighboring cloud bases, leaving gaps where the air is drier. Elsewhere the bank breaks into rounded cumulus. In moist, less stable areas, isolated cells grow into congestus towers and the strongest spread into cumulonimbus anvils. Deep cells become less common toward the poles. The model uses no terrain or ocean data and produces no rain.

Growing cumulus and tower walls have denser, more sharply defined edges. The transition to clear air widens in weak cells, along the base and in spreading anvil ice. Local variation follows the moving cloud field. Install the matching shader and noise volume together and restart KSP after updating.

At all flight resolutions, the renderer combines samples from successive frames. It tracks the distance to the visible cloud in the moving weather frame, then projects that point into the previous camera. A pixel that becomes visible behind a spacecraft starts fresh. The filter reduces grain inside opaque clouds while preserving sharp edges. The image settles over about ten frames. Scaled space and diagnostics skip this pass.

Low clouds mix two fixed size ranges. The broader one has about 2.4 times the wavelength of the smaller one. Humidity, stability and a slowly varying noise field control the mix. The aim is to vary the spacing and size of groups, inspired by [observations of organized trade-wind clouds](https://doi.org/10.1002/qj.3662).

Inside a continuous bank, small lobes fade into softer turbulence. Exposed edges keep sharper billows. The renderer estimates the extent of the bank before applying the height profile, so the thin upper surface can still shade like part of a broad layer. Larger folds distort the finer texture to reduce repetition. [NASA’s view over the Pacific](https://eol.jsc.nasa.gov/SearchPhotos/photo.pl?frame=016601&mission=ISS034&roll=E) illustrates the change in texture across a cloud deck.

In a mature storm the secondary turrets stay lower and closer to the main updraft. The column smooths and spreads outward under a thin ice canopy. The canopy follows a common height within each storm, with a small rise over the core and wisps stretched downwind. See the [WMO description of anvil clouds](https://cloudatlas.wmo.int/en/clouds-supplementary-features-incus.html) and [NASA’s orbital view](https://science.nasa.gov/resource/cumulonimbus-cloud-over-africa/). Overhangs block skylight even on the shaded side, and the storm can cast a shadow across a separate cloud bank.

The wind carries all cells around the planet. Their shapes evolve with game time on a six-hour loop in that moving frame. Each cell has a different phase within an hourly growth cycle. Setting wind to zero freezes both motion and evolution. For a closer view, fly between the ordinary top and stormTop near the equator. Distant orbital views use aggregate coverage.

The visual model draws on [Sandu and Stevens on deck breakup](https://journals.ametsoc.org/view/journals/atsc/68/9/2011jas3614.1.xml) and the WMO descriptions of [cumulus](https://cloudatlas.wmo.int/en/explanatory-remarks-and-special-clouds-cumulus.html) and [cumulonimbus](https://cloudatlas.wmo.int/explanatory-remarks-and-special-clouds-cumulonimbus.html). Timing, heights and distribution are artistic approximations.

## Build and test

Use 64-bit Python 3.12 on Windows with the .NET Framework 4.x C# compiler and a local KSP installation. Run from the source directory.

```powershell
python -m pip install --target .build/deps -r requirements.txt
python build.py --ksp "C:\Kerbal Space Program" --test
python build.py --ksp "C:\Kerbal Space Program" --install
```

The default path is the one shown above. The build reads the KSP and Unity reference assemblies from `KSP_x64_Data/Managed`. It builds the native library with Zig's MinGW toolchain, compiles the managed bridge, bakes the volume and validates all shader entry points through D3DCompiler 47. Output goes into `dist`. Only `--install` writes into KSP. For hot reload after a build, use `python build.py --assets-only --install`. This also restores the source copy of the configuration.

The optional `--test` runs the actual renderer on a hardware D3D11 device against synthetic depth and background buffers. It checks state restoration, image variation, preserved alpha and close foreground occlusion. Inspect `.build/view0.png` through `view6.png` for ground, mid-layer, above-layer, low orbit, distant planet, sunset and a foreground depth plane. Views 7 through 10 cover RSS Earth at the surface, at 11 km, in low orbit and in scaled space. View 11 places the camera among Kerbin clouds in low sunlight. Views 12 and 13 reverse the sun over the same dense bank with ground shadows disabled to test directional cloud shading. View 14 checks the horizon beside a tower. Views 15 through 18 compare the same location with towers on, off, 30 minutes later and after a full evolution cycle. Views 19 and 20 show RSS systems near the equator, and view 21 shows scattered Kerbin cumulus. Views 22 and 23 compare backlit edges at half and full resolution. Views 24 and 25 compare softer and sharper banks. Views 26 and 27 look across the side of a convective tower and under its anvil. These images use flat test backgrounds. In-game verification still matters.

The test then renders a 25-frame sequence at the default Kerbin settings. View 28 is the initial frame, 44 and 45 show the settled image, and 46 and 47 follow a camera pitch change. Views 48 through 52 test foreground occlusion and recovery, a skipped render event and jumps in game time.

Views 53 through 58 isolate sun shafts, reflected light and night conditions. Views 59 through 66 measure cloud opacity at four longitudes on each body. Views 67 and 68 show the same orbit 90 minutes apart in the moving weather frame. Views 69 and 70 check the brightness and contrast of a lower bank with and without an anvil casting a shadow across it. Ground shadows, sun shafts and surface reflection are disabled for this pair. Views 71 through 78 measure cloud coverage and the average length of continuous cloudy stretches along rows and columns at eight equatorial longitudes with towers disabled. View 79 looks across the top of a stratocumulus bank. The test measures fine texture, broader shading and the strength of the outer edge separately.

Views 80 through 87 sample vertical density sections at four latitudes per planet, including a humid case. The checks measure surface fog, the spread of cloud heights and gaps of at least 500 m between distinct decks. Views 88 and 89 look straight down and obliquely into a dense Earth bank at 5,200 m. The tests measure coherent arcs around the local vertical to catch sampling bands.

The test also renders eight scenes at 1920×1080. Compare `.build/detail27-default.png` (960×540 reconstructed after 16 frames), `detail27-native.png` (native resolution at the profile step count) and `detail27-fine.png` (native with 160 steps) at 100% zoom. The same files exist for views 19, 22, 26, 53, 79, 88 and 89. For screenshots in KSP set `divisor = 1` and `steps = 160`. Both settings increase GPU cost.

Use `python build.py --uhd` for the optional supersampling checks. This runs the standard tests and renders views 26, 27, 53, 79, 88 and 89 at 3840×2160, 7680×4320 and 15360×8640 with 160 steps. The harness renders overlapping tiles, discards the filter borders and box-averages the higher resolutions to 4K. Compare `.build/uhd27-1x.png`, `uhd27-2x.png` and `uhd27-4x.png` at 100%. These are offline reference renders. The in-game maximum is native resolution.

After a test build, run `.build/render.exe --benchmark` from the project root to time seven views at 1920×1080. Views 90–103 exercise the orbital paths, including matched flight and map cameras, depth occlusion, weather changes, time warp, the handoff and distant textures. The benchmark includes the 400 km map view (91). Each scene gets a cache warm-up and eight measurements including GPU readback. This measures the isolated renderer. KSP frame rates depend on other mods, hardware and the scene.

## Rendering and scope

- `tools/bake.py` generates periodic smooth fields and cellular distances in a seeded 128³ RGBA volume. All weather is procedural.
- `src/asvc.cs` finds the home body and sun, converts camera coordinates into the rotating body frame and applies wind from universal time. Radius, position and scaled-space conversion come from the running game.
- `native/renderer.cpp` copies scene depth and draws on the render thread. A D3D11 deferred context isolates the passes from Unity's graphics state. The native library uses a `.d3d11` extension to avoid managed assembly and asset loaders.
- `asvc.hlsl` intersects camera rays with a spherical cloud shell, integrates density, estimates optical depth toward the sun and reconstructs the result with depth-weighted filtering. The higher ice veil uses a thin sheet. As the projected pixel footprint grows, primary rays take fewer steps and light rays use longer strides. At large distances a filtered coverage estimate replaces individual puffs. Ground shadows darken visible pixels.

Tested on stock-size Kerbin with Deferred and Parallax Continued. Other graphics stacks, transparent effects, alternate cameras and MSAA can change depth or target orientation. Some softness and shimmer remain around thin edges and grazing angles. Fast camera movement can briefly blur overlapping cloud layers. The renderer has no precipitation, physical weather simulation or eclipse model. No compatibility claim is made for other cloud or atmosphere mods.

For another body, start by separating the home profile from body selection and scheduling a visible shell per body. Only the home body is selected now and rendering stops beyond 60 body radii.

The source tree includes a [weather generation design](docs/weather.md) and [offline experiments](tools/weather/README.md). These tools are separate from the game installation.

See `NOTICE.md` for provenance and `LICENSE` for the project license.
