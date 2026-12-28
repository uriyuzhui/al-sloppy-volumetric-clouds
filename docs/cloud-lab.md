# Cloud Lab

Launch `tools/cloud_lab/CloudLab.exe` directly from the checkout. Keep `CloudGpu.dll` beside it. Both binaries are included in the repo. The executable embeds the generated shader and the shipped noise volume. After editing either, rebuild in place with `python tools/cloud_lab/build_lab.py` using the same Zig setup as build.py. Use `--out .build/cloud-lab-next` for a side-by-side build if the current executable is in use. The tool uses Windows x64, .NET Framework and D3D11 feature level 11. It falls back to WARP if hardware creation fails.

## Inspect a shape

1. Choose Base lobes in the top bar and Lobe ID on the left. Gold marks the selected lobe. Colors show which primitive wins the maximum at each ray sample, composited through the volume.
2. Hide or solo a lobe. Add creates a custom ellipsoid. Built-in offsets use local radii. Moving the head leaves the generated tip and bud in place. Custom centers and radii use the warped frame with Z up. Rotation is around local Z. The original base and crown fades still apply.
3. Step through domain warp, broad folds and fine erosion. These switches temporarily suppress later amplitudes. The shader's height fades and base noise remain active at every stage.
4. Drag to orbit, right-drag to pan, wheel to zoom. Density slice cuts perpendicular to the view. Positive slice depth moves toward the camera. Front and top presets center the plane in depth. Sun visibility shows approximate direct transmission accumulated along the view ray.
5. Save a .cloud scene for further editing. Reopening restores all stages. Export PNG renders the visible stage at 1920 × 1080. Scenes are local study files and do not change the game.

## In-game controls

Open **ASVC → CLOUD**. Move a slider or type a value, then choose **Apply (Reload)**. **Discard edits** restores the last applied settings. The CLOUD section shares pending edits with Quality, Appearance and the active planet section.

The first two sliders apply to all cloud types on both planets. Both accept 0 to 10 and default to 1.0. Apply reloads them during flight.

- **Edge width scale** (`edgeWidthScale`) multiplies each density transition's width around its original midpoint. Zero gives a hard threshold where sampling filters permit it. Values above 1 soften edges.
- **Frequency scale** (`frequencyScale`) multiplies the spatial frequency of cloud detail. At 2 the features are half as wide. Zero removes spatial variation from the scaled noise coordinates. Weather and cell placement remain independent.

The next two sliders set replay cumulus values before scaling.

- **Noise frequency** ranges from 0.001 to 0.5. The default 0.093 keeps the original spatial scale. Doubling it to 0.186 halves the spacing of the noise features without changing the placement of cloud cells.
- **Edge width** ranges from 0.001 to 0.3. Increasing the default 0.065 softens the boundary. Distant samples still enforce a minimum width based on their footprint.

Both values apply to replay cumulus for Kerbin and Earth. The lab and game share those controls but use different coordinate frames and lighting. The game does not load .cloud scenes.

## Live timing

The build reads the active quality preset in settings.cfg.default. Balanced starts at 32 steps, 8 sunlight probes, 0.03 transmission cutoff and a flight divisor of 2 applied to the 2560 × 1440 test target. Under **View & light**, **Ray steps** controls camera sampling and **Sunlight probes** controls self-shadow sampling (1 to 64). Higher probe counts smooth shadow bands and increase rendering cost in lit and shadow previews. Scenes save both values. Older scenes use the preset's sunlight probe count.

The render size is the internal image. Display size is the image after scaling to fit the window. The visible preview renders fresh frames at a fixed resolution even during interaction. The half-second FPS and frame time include UI work. Draw + readback measures the synchronous render call, including CPU transfer. Compare settings at the same window size and camera. The meter pauses when minimized. Use these timings to compare viewer settings. KSP has additional rendering costs.

## Fidelity and checks

The builder extracts the inner replayCumulus calculation and noise3 from asvc.hlsl. It inserts lobe transforms and adjustable amplitudes in the extracted copy. The viewer supplies synthetic cell traits, normalized coordinates, a fixed noise frame and zero cell border distance. It omits weather, cell selection, neighboring cells, temporal reconstruction and atmosphere. The orthographic preview uses a separate direct light march. Compare morphology here and validate lighting and performance in the full renderer.

Run `tools/cloud_lab/CloudLab.exe --test .build/runs/cloud-lab/check | Out-Null` in PowerShell to wait for the two-size window smoke test and the rendering fixtures. Append --warp before the pipe to force software rendering. Check the exit code and inspect the PNGs. A failure writes a sibling .log. Times include CPU readback.

## Camera sampling

The game and Cloud Lab use the same `cameraPhase` function from `asvc.hlsl` and the same 64 × 64 blue-noise tile. Each sample stays inside its interval. The lab uses the first temporal phase for a stable preview and PNG export. The density slice reads the requested plane directly. The smoke test saves `banding.cloud` and `banding.png` at 18 degrees and 24 steps to make layering and grain easier to spot.

Flight measures distance away from the camera, so it passes negative entry distance. The orthographic lab marches toward decreasing depth and passes the signed near coordinate. The game recalculates the offset for each adaptive interval and whenever it subdivides a cloud edge. Empty intervals use the same offset when tracking the last clear probe. Lighting, weather and temporal reconstruction remain specific to the game.
