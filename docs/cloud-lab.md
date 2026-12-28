# Cloud Lab

Run `python tools/cloud_lab/build_lab.py` from the repo with the same Zig setup as build.py. Launch `.build/cloud-lab/CloudLab.exe` with CloudGpu.dll beside it. The executable embeds the generated shader and the shipped noise volume. Rebuild after editing either. Use `--out .build/cloud-lab-next` for a side-by-side build if the current executable is in use. The tool uses Windows x64, .NET Framework and D3D11 feature level 11. It falls back to WARP if hardware creation fails.

## Inspect a shape

1. Choose Base lobes in the top bar and Lobe ID on the left. Gold marks the selected lobe. Colors show which primitive wins the maximum at each ray sample, composited through the volume.
2. Hide or solo a lobe. Add creates a custom ellipsoid. Built-in offsets use local radii. Moving the head leaves the generated tip and bud in place. Custom centers and radii use the warped frame with Z up. Rotation is around local Z. The original base and crown fades still apply.
3. Step through domain warp, broad folds and fine erosion. These switches temporarily suppress later amplitudes. The shader's height fades and base noise remain active at every stage.
4. Drag to orbit, right-drag to pan, wheel to zoom. Density slice cuts perpendicular to the view. Positive slice depth moves toward the camera. Front and top presets center the plane in depth. Sun visibility shows approximate direct transmission accumulated along the view ray.
5. Save a .cloud scene for further editing. Reopening restores all stages. Export PNG renders the visible stage at 1920 × 1080. Scenes are local study files and do not change the game.

## In-game controls

Open **ASVC → Clouds**. Move a slider or type a value, then choose **Apply (Reload)**. **Discard edits** restores the last applied settings. The Clouds section shares pending edits with Quality, Appearance and the active planet section.

- **Noise frequency** ranges from 0.001 to 0.5. The default 0.093 keeps the original spatial scale. Doubling it to 0.186 halves the spacing of the noise features without changing the placement of cloud cells.
- **Edge width** ranges from 0.001 to 0.3. Increasing the default 0.065 softens the boundary. Distant samples still enforce a minimum width based on their footprint.

Both values apply to replay cumulus for Kerbin and Earth. The lab and game share those controls but use different coordinate frames and lighting. The game does not load .cloud scenes or use the experimental camera sampler.

## Live timing

The build reads the active quality preset in settings.cfg.default. Balanced starts at 32 steps, 8 sunlight probes, 0.03 transmission cutoff and a flight divisor of 2 applied to the 2560 × 1440 test target. Loaded scenes retain their saved step count.

The render size is the internal image. Display size is the image after scaling to fit the window. The visible preview renders fresh frames at a fixed resolution even during interaction. The half-second FPS and frame time include UI work. Draw + readback measures the synchronous render call, including CPU transfer. Compare settings at the same window size and camera. The meter pauses when minimized. Use these timings to compare viewer settings. KSP has additional rendering costs.

## Fidelity and checks

The builder extracts the inner replayCumulus calculation and noise3 from asvc.hlsl. It inserts lobe transforms and adjustable amplitudes in the extracted copy. The viewer supplies synthetic cell traits, normalized coordinates, a fixed noise frame and zero cell border distance. It omits weather, cell selection, neighboring cells, temporal reconstruction and atmosphere. The orthographic preview uses a separate direct light march. Compare morphology here and validate lighting and performance in the full renderer.

Run `.build/cloud-lab/CloudLab.exe --test .build/cloud-lab/check | Out-Null` in PowerShell to wait for the two-size window smoke test and eight captures. Append --warp before the pipe to force software rendering. Check the exit code and inspect the PNGs. A failure writes a sibling .log. Times include CPU readback.

## Sampling prototype

Camera sampling starts enabled. Clear the checkbox to compare with the original box-aligned march. It affects preview and PNG export, stays independent of .cloud files and leaves the density slice unchanged. Open the smoke test's check/banding.cloud for a deliberately harsh 18 degree, 24 step comparison. Low step counts can still show stippling.

The build embeds tools/cloud_lab/sampling.hlsli. To swap the sampling rule, replace cameraPhase and rebuild Cloud Lab. The function takes signed entry depth in a shared camera frame, positive step length in the same units and a per-pixel value in [0,1). It returns a fractional offset within the first step. The lab marches toward decreasing depth. For a uniform segment marching toward increasing depth, pass the negated entry depth. Keep the existing interval weights and step count. Re-evaluate the phase for each uniform segment. Adaptive steps, temporal history and perspective motion require separate flight validation before adoption.
