# Renderer stored-field refactor plan

**Status:** Stage 1 shipped · **Branch:** `refactor/renderer-stored-field` (rebased onto `8411f64`, v0.1.1) · **Line references** are against `d7a652b` unless stated otherwise

**Source analysis:** Hermes conversation `local-a9897abe176b92d480ab0f57b1c5593a4610e4622bac288265c50c6df73b8b56` — *"Evaluate superior reconstruction architecture"* (2026-12-20), including the NVIDIA STBN follow-up. The analysis read the source worktree, which carried uncommitted work (including an untracked `docs/performance.md`) on top of `d7a652b`; line references below are against `d7a652b` unless stated otherwise.

**Goal:** Replace the per-ray procedural density and nested shadow marching in the renderer with a stored cloud field — camera-centred density cascades and a separate lighting volume — while the weather generation path stays byte-identical.

**Architecture in one sentence:** evaluate the existing cloud model into camera-centred 3D grids, light the grids in their own pass, and let the view passes read stored density and lighting through ordinary texture lookups.

**Tech stack:** Direct3D 11, shader model 5 pixel-shader passes only (no compute shaders, no new runtime dependencies), the single `asvc.hlsl` file, the standard-library-free C++ in `native/renderer.cpp`, and the existing offscreen harness in `tests/render.cpp`.

> **Implementation status (2026-12-21, this branch).** Stage 0 is in place (`Configure(flags)` + `--flags N`, 7 profile stamps, archived baseline corpus).
> Stage 1 shipped and is the default: a 128³ RG16F lighting volume (32 km extent, 250 m voxels, 16 slices/frame, double-buffered, key/drift/history-reset invalidation) replaces the 15-probe `optical()` march in `lighting()`; sky-occlusion probes stay procedural and hits nearer than 2.5–5 km keep the procedural march. Measured on the offscreen harness: mean GPU frame time −11.6%, p95 −3.2%, trace −13.0%, dense-cloud frames −40…−44% (all-divisor panel summary −14.8% mean, −16.3% p95); `tests/check.py` and `tests/check_sequence.py` pass unchanged.
> Stage 2 (stored density cascades) and Stage 3 (fixed-resolution full grid) were prototyped behind bits 1 and 2 and **rejected by the gates**: full-grid procedural density costs 10.1× the settled sparse path (8.2× with the lighting volume), and the near-field fixtures (0.3 m/px edges, 22 px edge-width limit, 1080p wall grain) require sub-voxel procedural density that a feasible cascade cannot store. Both stay off by default. Stages 4–5 remain future work.
> **Rebased onto v0.1.1 (`8411f64`) and re-verified.** The volume moved to SRV slot **t17** (main's `fxOnWhite` now owns t16), the frame constants follow `foregroundFX`, and the 7-stamp benchmark merged with the new zoom/high-limb/handoff sequences. On that base, all-divisor benchmark mean 9.52 → 8.24 ms (−13.4%, p95 25.58 → 20.27 ms; divisor 1 −11.4%, divisor 2 −18.9%); the dense Earth-deck view drops 26.95 → 16.02 ms at divisor 1 (−40.6%). `--flags 0` stills are byte-identical to `main`, and `tests/check.py` and `tests/check_sequence.py` exit 0. A cold rebuild bakes 128 slices over 8 frames at roughly 0.4–0.9 ms/frame, then the volume pays back at the steady rates above.

---

## 1. Why this refactor

The analysis found three structural costs in the current renderer:

1. **Density and lighting are evaluated inside every view ray.** `Volume()` (`GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl:1229`) traces 32–96 primary steps (`:1309`, loop `:1364`). Every step evaluates `density()` → `weather()` + `convection()` (`:353`, `:221`). Every lit hit then calls `lighting()` (`:640`), which runs `optical()` — a 15-probe shadow march (`:511`) — plus two cone probes for sky occlusion (`:683`), a bounce density lookup (`:696`) and five `sunMap` samples (`:698`). Work per pixel is roughly `intervals × density + lit intervals × (15 shadow densities + probes)`.
2. **Image history is part of the algorithm.** In settled views `draw()` traces only one pixel per 2×2, 3×3 or 4×4 block (`native/renderer.cpp:446`) into a compact viewport (`:498`); `March()` relocates the sample positions (`asvc.hlsl:1476`); `Accumulate()` (:1530) rebuilds the remaining pixels from previous depth, range, parallax, neighbour confidence and spatial bounds; `Resolve()` (:1749) widens its kernel with history age and low step budget (`:1794`). Most of the defects reported by the analysis — horizon bands, thin edges flashing in wind, sparse misses, handoffs between volume and shell — come from that class, and the recorded measurements showed the lighter march and sparse updates interacted: each removed work the other relied on.
3. **The same field exists several times.** `Volume`, `Orbit` (:998), `distantDeck` (:753), `cirrus` (:739) and `shafts` (:800) each carry tuned formulas and are hand-blended: `farBlend`/`lod` inside `Volume()` (:1263), the `orbit.x` cross-fade in `March()` (:1483). Transitions are maintained by matching formulas and screenshots.

The analysis also recorded that the earlier 512² input cache (`docs/technical-note.md:72`) gave small, mixed gains because density, erosion, lighting and shadows stayed procedural. Storing only the weather inputs is not enough; the win requires storing the **shape** and moving **lighting** out of the view loop.

## 2. Scope

### In scope

- `GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl` — renderer functions only (density fill, lighting, integration, accumulation, resolve, orbital shells).
- `native/renderer.cpp` — new resources, passes, scheduling, constants, removal of the sparse-update machinery.
- `tests/render.cpp`, `tests/check.py`, `tests/check_sequence.py` — baseline captures, new checks, diagnostic modes.
- `docs/technical-note.md` — update the rendering sections when a stage ships.
- `build.py` only if a new baked asset is added (Stage 5 STBN texture).

### Frozen: weather generation (this refactor must not change it)

Treat the following as read-only for the whole branch. Inputs to the stored field are exactly the existing `weather(p)` / `density()` functions.

| Area | Frozen items |
| --- | --- |
| Files | `native/weather.h`, `native/earth.h`, `tools/weather/**`, `tools/bake.py` |
| Shader functions | `curlFront` (:54), `weatherScale` (:62), `frontsAt` (:64), `fronts` (:75), `weatherAt` (:85), `geographic` (:133), `earthSample` (:139), `oblique` (:155), `earthColumn` (:162), `earthOffset` (:173), `earthWeather` (:177), `weather` (:196), `BakeWeather` (:832) |
| Native weather path | `EarthProvider::init/record` (`native/earth.h`), `prepareWeather` and `bakeStrip` (`native/renderer.cpp:236`, `:257`), the `weatherA`/`weatherB`/`layers0..1`/`state0..1`/`orbitalDetail` bindings and the `Schedule` strip budget |
| Weather tests | `tests/weather.py`, `tests/climate.py`, `tests/check_earth.py` (run unchanged) |

Deferred beyond this branch: collapsing the duplicated weather implementations (HLSL / Python / C++) into one code path — analysis point 4.

### Explicitly not in scope

- New user-facing settings or profile keys. The C# side (`src/asvc.cs`) should stay untouched; the dev-only switch in the native library (§3.8) covers A/B testing.
- Any change to `home.cfg` / `rss.cfg` schema, `frame[36]` layout, or `SubmitFrame`/`SubmitEarth` signatures.

## 3. Target architecture

### 3.1 Pass pipeline

Current, per camera event (`native/renderer.cpp:349`):

```
[weather strips] → [Transmission 256² sunMap] → [March: Volume(+Orbit blend)   stride 1..4]
                                               → [Accumulate: history reconstruction ]
                                               → [Resolve: bilateral upscale + composite + haze]
```

Target (stages in brackets):

```
[weather strips]                     (unchanged)
[DensitySlice → cascade C0/C1 + mips]      (Stage 2, one slice budget per frame)
[LightSlice → 64³ lighting volume L]       (Stage 1, reads procedural density; Stage 2 reads cascades)
[Volume: fixed internal res, field + one lighting lookup per lit sample]  (Stages 2, 3)
[Accumulate: optional AA reprojection only]                              (Stage 3)
[Resolve: bilateral upscale + composite + haze]                          (unchanged shape)
[Orbit / distant deck / cirrus / shafts: coarse field mips + shading]    (Stage 4)
```

All new passes are fullscreen pixel-shader draws recorded on the existing deferred context `ctx` between the existing draws and `FinishCommandList` (`renderer.cpp:528`), so a frame's updates execute atomically with that frame. Pass names, resources and budgets are given per stage below.

### 3.2 Stored density cascades (Stage 2)

Camera-centred cubes of `64³` voxels aligned to the rotating weather frame, origin snapped to a voxel lattice:

| Cascade | Extent | Voxel | Contents | Refresh |
| --- | --- | --- | --- | --- |
| C0 (near) | 16 km | 250 m | `density(p, h, weather(p), fine=true, …)` | on weather key change or after the camera drifts past 18% of extent |
| C1 (mid) | 64 km | 1 km | `density(p, h, weather(p), fine=false, …)` | same key, refreshed less often (coarser cascade can reuse the C0 trigger) |

- Format `DXGI_FORMAT_R16G16_FLOAT` (4 B/voxel): `R` = density, `G` = same value at base level. Mips are built by a small `FieldMips` slice pass: `R` averages the 8 children (for LOD sampling), `G` takes the max (occupancy). `G == 0` at a coarse mip lets the integrator skip an empty interval.
- Sampling is trilinear `SampleLevel` (`R` channel). The view selects C0 inside its box, else C1; the overlap is resolved by distance to the camera, and a narrow shell blends the two cubes to hide the boundary.
- **Incremental fill:** the grid is anchored to a lattice cell and only re-centres when the camera drifts beyond a threshold (hysteresis); when it re-centres, the whole cube is rebuilt over a slice budget (8 slices per frame → 8 frames for 64³). This keeps the fill cost off the common case. Incremental slab reuse (copy retained voxels, fill only the exposed shell) is a follow-up optimisation, not required to prove the design.
- **Near-field detail:** C0 is filled with `fine=true`. If Stage 2 captures show sub-voxel erosion loss at 250 m, the decision point is Task 2.6 (procedural erosion on top, finer C0, or accept).
- **Ordering invariant:** when a frame updates both cascades and the lighting volume, the density slices are recorded first, then the lighting slices read them; RTVs are unbound before the same texture is bound as an SRV (`OMSetRenderTargets(0,nullptr,nullptr)` as in `bakeStrip`, `renderer.cpp:250`). D3D11 forbids reading and writing the same subresource in one draw; fill passes never read their own target.

### 3.3 Lighting volume (Stage 1, then fed by the cascades)

A `64³` `DXGI_FORMAT_R16G16B16A16_FLOAT` cube over a 32 km box around the camera (500 m voxels), double-buffered (`light[2]`), with these channels:

| Channel | Content | Replaces in `lighting()` |
| --- | --- | --- |
| `R` | sun optical depth `τ` returned by `optical()` | the 15-probe shadow march (`:646`, `:511`) |
| `G` | `remote` term returned by `optical()` | the same (`:649`) |
| `B` | sky-occlusion `cover` from the two `sampleDensity(…, cone)` probes | the two cone probes (`:683`) |
| `A` | spare | — |

- **Stage 1 bake** (`LightSlice`, one Z slice per draw): per voxel, `p = lightGrid.xyz + uvw·extent`; `w = weather(p)`; `path = optical(p, w, cell, 0, voxelPhase, 0)`; `cover` from the two `lighting()` probes with fixed `sunPhase = .5`. Reusing `optical()` unchanged keeps the lighting definition identical to today's.
- **Stage 2 bake** switches the same pass to march the stored cascades (trilinear `density` lookups) instead of procedural density; this makes refresh cost a fraction of a millisecond-scale texture pass.
- **Sampling:** `lighting()` computes `luv = (p − lightGrid.xyz) / lightGrid.w`, samples at `SampleLevel(wrapLinear, luv, 0)`, and fades to the existing procedural path across the outer 10% shell of the cube (`fade = 1 − smoothstep(.40, .49, max|uvw−.5|)`), blending `path` with the fade; `cover` is taken from the volume for any fragment inside the box. Outside the cube or when no volume is published, the code runs today's `optical()` and probe block unchanged.
- **Publishing:** writes go to the inactive buffer; the active buffer is only swapped when all 64 slices are complete, mirroring the "only completed maps are exposed" rule of the weather atlas (`renderer.cpp:234`, `:297`). Slice progress is held in a local copy during recording and committed after `ExecuteCommandList` succeeds (`:528–540`); the failure branch in `drawEvent` (`:563`) discards pending progress.
- **Refresh cadence:** stale light is acceptable (a small brightness change versus a rejected history sample that removes the cloud). The key that invalidates the volume is `{anchor cell, style[2] phase, style[0], orbit[1] blend, layer[2], eye.w, temporal[3], Earth flag}` — the same idea as `atlasKey` (`renderer.cpp:267`). Slice budget 8/frame.

### 3.4 Fixed-resolution integration and optional AA (Stage 3)

- The internal grid is always the full `rw×rh` from `options[0]` (`renderer.cpp:364`). Delete the stride selection (`:446–471`), the compact viewport (`:498–501`), `p.orbit[2]=stride` (`:471`), `March()`'s position rewrite (`asvc.hlsl:1476–1481`) and `updateOffset()` (`:1463`).
- `Volume()` drops the `orbit.z<2` lighting-reuse test (`:1433`); lighting is a lookup, so every lit sample can afford it.
- `Accumulate()` becomes an AA-only reprojection: keep the previous-camera reprojection math (`:1640–1662`), confidence from depth/range match and parallax, and `o.light = lerp(current, prior, w)`. Delete the spatial reconstruction: neighbour `estimate`, `residual`/`support`, `sampleHistory` cubic (`:1494`), `previousShadow` carry (`:1514`), `lo`/`hi` clamps, `fresh` branches. An invalid history sample resets to the current frame and costs smoothness only. Reuse `history[2]`/`ranges[2]` storage; merging them is a cleanup task.
- `Resolve()` keeps the bilateral/coherence upscale (`:1749–1836`) but drops the low-budget radius widening (`:1796`) and the history-age radius growth (`:1794`).
- Pause reuse (`stillFrames`/`reuse`, `renderer.cpp:472–480`) stays; it is orthogonal.

### 3.5 One field for volume, distant deck and shells (Stage 4)

- Add a far cascade C2 (`64³` over 256 km, 4 km voxels) and select cascade by footprint; `distantDeck()` (`asvc.hlsl:753`) and the `lod`/`farBlend` handoff (`:1263–1277`) become cascade picks with a blend shell.
- `Orbit()` (`:998`) reads coverage/top from the coarse cascade mips instead of `bankProfile`/`atlas`/`hemisphere`/`earthBank`/`formations` (`:958`, `:895`, `:935`, `:924`). Earth-specific shading stays: twilight tints, horizon-dip daylight, limb veil and normal-derived relief are shading functions over field-derived coverage, not generators.
- Delete the `orbit.x` cross-fade in `March()` (`:1483`); one trace path with LOD replaces the volume/shell blend.
- Ground shadows and `shafts()` (`:800`) read the lighting/transmittance field; the 2D `Transmission` pass (`:572`, `renderer.cpp:483`) is retired when the volume covers its 40 km local domain.

### 3.6 Verification model

- The offscreen harness (`tests/render.cpp`) already submits frames through the production callback, captures 28 stills, 1080p detail triplets, a step sweep, benchmarks with pass-boundary stamps, tiled UHD, and ten motion sequences; `tests/check.py` and `tests/check_sequence.py` assert on the captures. That harness is the fixed corpus the analysis asked for.
- Stage 0 freezes the `d7a652b` outputs and timings under `.build/baseline/` so every stage is measured against the same reference.
- Kill criterion (from the analysis): if a stage does not lower 95th-percentile frame cost on the corpus while reducing artifact counts and keeping the existing checks green, stop, keep the current renderer, and record the negative result.

### 3.7 VRAM budget

Technical-note ceiling: 32 MiB incremental VRAM (`docs/technical-note.md:136`).

| Resource | Format | Size with mips | Count | Total |
| --- | --- | --- | --- | --- |
| Lighting volume (Stage 1) | 64³ RGBA16F | 2.29 MiB | 2 (ping-pong) | 4.58 MiB |
| Density C0 + C1 (Stage 2) | 64³ RG16F | 1.14 MiB each | 2 | 2.29 MiB |
| Density C2 (Stage 4) | 64³ RG16F | 1.14 MiB | 1 | 1.14 MiB |
| STBN scalar (Stage 5) | 128×128×64 R8 | 1.00 MiB | 1 | 1.00 MiB |

Stages 1–3: ≈ 6.9 MiB; all stages: ≈ 9.0 MiB. If C0 needs `fine` detail at a finer grid (96³: 3.86 MiB RG16F with mips) the budget still holds.

### 3.8 Dev switch

Add one exported native function, no C# change:

```cpp
// renderer.cpp
API void Configure(int flags);   // bit0 lighting volume, bit1 density cascades,
                                 // bit2 fixed-resolution integration, bit3 unified field, bit4 STBN
```

`Renderer::draw` resets history and volumes when the flag value changes. `tests/render.cpp` gains `--flags N` to capture legacy (`0`) and new paths in one run. At the end of each stage the legacy path for that piece is deleted and the flag bit retired.

## 4. Stages

| Stage | Change | Main payoff | Risk | Gate to pass |
| --- | --- | --- | --- | --- |
| 0 | Baseline corpus, `Configure` switch, weather-freeze guard | Measurable, safe start | none | baseline suite green |
| 1 | Lighting volume over procedural density | Removes the 15-probe shadow march + 2 cone probes per lit sample | coarse voxels soften shadow edges | all checks green; `--benchmark` p95 down; lighting Δ recorded |
| 2 | Density cascades C0/C1 | View and lighting samples become texture lookups | fill cost, cascade seams | field-vs-procedural `style.w` comparison; checks green; p95 down again |
| 3 | Fixed internal grid; retire sparse march/history reconstruction | Constant frame cost, no stillness-dependent sampling, fewer temporal artifacts | AA quality | sequences: flashes/changes/bands ≤ baseline; p95 down |
| 4 | One field for distant deck, shells, orbit | Removes handoff artifacts; orbit reads same field | largest scope | transition/limb/orbit/UHD checks; kill criterion |
| 5 | STBN sampling (bounded) | Fewer steps at equal quality | licensing, temporal indexing | equal artifacts at lower steps, else drop |

Each stage is a separate set of commits on the branch; the tree must pass `tests/check.py` and `tests/check_sequence.py` at every commit.

---

## 5. Stage 0 — Baseline and guardrails

### Task 0.1 — Bring up the offscreen harness in this worktree

**Files:** none tracked (`.build/` is ignored).

**Steps**

1. Install the harness dependencies into `.build/deps` (the layout `build.py` and both check scripts expect; Python 3.12 matches the wheels):

   ```bash
   py -3.12 -m pip install --target .build/deps -r requirements.txt
   ```

2. Bake the noise volume the harness reads:

   ```bash
   py -3.12 -c "import sys; sys.path.insert(0,'.build/deps'); from tools.bake import bake; bake().tofile('.build/billow.raw')"
   ```

3. Build the harness exactly as `build.py:32-34` does:

   ```bash
   py -3.12 - <<'PY'
   import importlib.util, os, subprocess, sys
   sys.path.insert(0, '.build/deps')
   os.environ['ZIG_GLOBAL_CACHE_DIR'] = os.path.abspath('.build/zig')
   zig = os.path.join(os.path.dirname(importlib.util.find_spec('ziglang').origin), 'zig.exe')
   subprocess.run([zig, 'c++', '-O2', '-fno-exceptions', '-fno-rtti', '-nostdlib++',
                   'tests/render.cpp', '-ld3dcompiler_47', '-ld3d11', '-o', '.build/render.exe'], check=True)
   PY
   ```

   Expected: `.build/render.exe` starts and prints lines beginning `Rendering …`.

### Task 0.2 — Capture and archive the baseline corpus at `d7a652b`

**Files:** `.build/baseline/**` (ignored).

**Steps**

1. Run the still, detail, sweep and benchmark passes and all ten sequences:

   ```bash
   .build/render.exe
   .build/render.exe --detail
   .build/render.exe --benchmark
   .build/render.exe --sweep
   for mode in --sequence --limb --wind --near --grazing --edge --shadow --zoom --transition --climb; do
     .build/render.exe "$mode"
   done
   py -3.12 tests/check.py
   py -3.12 tests/check_sequence.py
   ```

2. Copy `.build/*.rgba` and the console logs into `.build/baseline/` (keep `check.py` stdout beside them; it prints the metric lines the gates compare: grain, edge strength, flicker, coverage, banding).

3. Write `.build/baseline/manifest.json`: commit (`d7a652b`), date, and every printed metric. Expected: all assertions pass; this file is the reference for the rest of the branch.

### Task 0.3 — Add the `Configure(int flags)` switch and profile stamps

**Files:** `native/renderer.cpp`, `tests/render.cpp`

**Steps**

1. Extend the profiling block (`renderer.cpp:28-34`) under `ASVC_PROFILE` with stamps for the new passes; add `light_ms` and `field_ms` columns to the `--benchmark` header (`tests/render.cpp:238`) while keeping the existing `sun_ms`, `trace_ms`, `history_ms`, `composite_ms` columns in place.
2. Add `static int experiment = 0;` and:

   ```cpp
   API void Configure(int flags) {
       Guard lock;
       renderer.resetHistory();   // age=0, epoch[..]=INT64_MIN, clear new volumes
       experiment = flags;
   }
   ```

   Read `experiment` in `Renderer::draw` to gate new passes; when a flag bit is set but resources are missing, fall back to the legacy path.
3. `tests/render.cpp`: parse `--flags N` in `main`, call `Configure(N)` after `Setup`. Captures overwrite `.build/*.rgba` on every run, so copy outputs to `.build/stage<N>/` after each run (see Task 0.2).

**Verification:** `.build/render.exe --flags 0` produces byte-identical `.build/view*.rgba` against `.build/baseline/` (`cmp` on at least `view0`, `view14`, `view26`). Expected: identical.

### Task 0.4 — Weather-freeze guard test

**Files:** create `tests/check_weather_frozen.py`

**Steps**

1. The script asserts the frozen files' SHA-256 against values recorded at `d7a652b`:

   ```python
   FILES = ['native/weather.h', 'native/earth.h', 'tools/bake.py', 'tools/weather/synoptic.hlsl', ...]
   ```

2. It extracts the bodies of the frozen shader functions by brace matching from `asvc.hlsl` and compares their hashes to recorded values: `curlFront`, `weatherScale`, `frontsAt`, `fronts`, `weatherAt`, `geographic`, `earthSample`, `oblique`, `earthColumn`, `earthOffset`, `earthWeather`, `weather`, `BakeWeather`.
3. Run `py -3.12 tests/check_weather_frozen.py` before every commit; expected `weather generation frozen: OK`.

**Stage 0 gate:** baseline suite passes; `--flags 0` reproduces baseline; guard passes. Commit each task.

---

## 6. Stage 1 — Lighting volume over the procedural field

**Objective:** `lighting()` stops running `optical()` and the cone probes; it reads a `64³` volume that a separate pass refreshes at lower cadence. Density stays procedural.

### Task 1.1 — `Volume` resource type and light targets

**Files:** `native/renderer.cpp`

**Steps**

1. Add after `Target` (`renderer.cpp:70`):

   ```cpp
   struct Volume {
       Ref<ID3D11Texture3D> texture;
       Ref<ID3D11ShaderResourceView> read;
       void clear() { read.clear(); texture.clear(); }
       bool create(ID3D11Device* device, UINT n, DXGI_FORMAT format) {
           D3D11_TEXTURE3D_DESC d = {};
           d.Width = d.Height = d.Depth = n;
           d.MipLevels = 1; d.Format = format;
           d.Usage = D3D11_USAGE_DEFAULT;
           d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
           CHECK(device->CreateTexture3D(&d, nullptr, &texture.p));
           read.clear();
           CHECK(device->CreateShaderResourceView(texture.p, nullptr, &read.p));
           return true;
       }
       bool slice(ID3D11Device* device, UINT z, Ref<ID3D11RenderTargetView>& view) {
           D3D11_RENDER_TARGET_VIEW_DESC r = {};
           r.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
           r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
           r.Texture3D.FirstWSlice = z; r.Texture3D.WSize = 1;
           CHECK(device->CreateRenderTargetView(texture.p, &r, &view.p));
           return true;
       }
   };
   ```

2. In `Renderer` add `Volume light[2]; int lightSlice[2] = {}; bool lightReady[2] = {}; float lightKey[8] = {}; float lightOrigin[3] = {};` and a `resetHistory()` that clears them together with `age` and `epoch`.
3. Create the two volumes lazily on the first enabled frame (64³, `DXGI_FORMAT_R16G16B16A16_FLOAT`), like `sunlight.create` (`renderer.cpp:182`).

**Verification:** rebuild; no behaviour change with `--flags 0`.

### Task 1.2 — `LightSlice` entry point, compiled and validated

**Files:** `GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl`, `native/renderer.cpp`

**Steps**

1. Append to `cbuffer Frame` (`asvc.hlsl:2-5`), after `orbit`:

   ```hlsl
   float4 lightGrid;   // xyz = grid min corner, w = extent (m)
   float4 lightInfo;   // x = slice, y = 1/N, z = N, w = 1 when a complete volume is bound
   float4 grid0, grid1;// Stage 2 cascades (zero in Stage 1)
   float4 fieldInfo;   // Stage 2: x = slice, y = cascade, z = fine flag, w = valid mask
   ```

   and declare the volume texture beside the existing ones (after `asvc.hlsl:17`):

   ```hlsl
   Texture3D<float4> lightVolume : register(t16);
   ```

   Mirror the four `float4`s at the end of `struct Params` (`renderer.cpp:42-48`); Appendix A is the canonical layout. The trailing fields are zero-initialised by existing aggregate initialisers in `tests/render.cpp`; `SubmitFrame` copies only up to `offsetof(Params, target)` (`renderer.cpp:626`), so the C# layout is untouched.

2. Add the stub, compile it in `shaders()` (`renderer.cpp:124`) and list it in `Validate()` (`:646`):

   ```hlsl
   float4 LightSlice(Raster r) : SV_Target {
       return float4(0, 0, 0, 1);
   }
   ```

**Verification:** rebuild and run `.build/render.exe --flags 0`. Expected: shader compiles, output unchanged (compile errors surface as `Setup` failure).

### Task 1.3 — Implement the lighting bake

**Files:** `asvc.hlsl`

**Steps**

1. Fill one Z slice:

   ```hlsl
   float4 LightSlice(Raster r) : SV_Target {
       float3 p = lightGrid.xyz + float3(r.uv.x, r.uv.y, (lightInfo.x + .5) * lightInfo.y) * lightGrid.w;
       float4 w = weather(p);
       Cell cell = emptyCell();
       float phase = frac(sin(dot(p, float3(12.9898, 78.233, 37.719))) * 43758.5453);
       float2 path = optical(p, w, cell, 0, phase, 0);
       float3 up = normalize(p);
       float3 side = sun.xyz - up * dot(up, sun.xyz);
       float3 a = p + (up * 310 + side * 170) * style.x;            // sunPhase = .5 constants
       float3 b = p + (up * 1130 - side * 370) * style.x * .61;
       float nearCover = sampleDensity(a, altitude(a), w, false, cell, .028);
       float farCover  = sampleDensity(b, altitude(b), w, false, cell, .065);
       float cover = 1 - exp(-.235 * nearCover - .165 * farCover);
       return float4(path.x, path.y, cover, 1);
   }
   ```

   The probe offsets are the `lighting()` expressions (`:681-682`) evaluated at a fixed `sunPhase = .5`; the voxel-phase shadow stagger replaces `frac(jitter + phase)` so refreshes are deterministic.

2. Keep `optical()` itself untouched — it remains the fallback and the far-path definition.

**Verification:** temporary debug output (write `lightVolume` to fullscreen via a diagnostic `style.w == 6` branch) inspected on one flight camera; `path.x` in [0, 5], `cover` in [0, 1].

### Task 1.4 — Schedule, publish and bind the volume

**Files:** `native/renderer.cpp`

**Steps**

1. In `draw()`, after the weather preparation block (`:438-441`) and before the view draw, when the lighting bit is enabled, the view is not orbiting (`p.orbit[0] < 1`), `!reuse`, and a volume is needed:
   - Compute the anchor: `pitch = extent/64`; `center = round(eye/pitch)*pitch`; `origin = center - extent/2`. Keep the current anchor while the camera stays inside `|eye − center| < 0.18·extent` on all axes; otherwise adopt the new anchor and start a rebuild.
   - Key: `{origin cell xyz, p.style[2], p.style[0], p.orbit[1], p.layer[2], p.eye.w, p.temporal[3], Earth flag}`. On key change: reset the inactive buffer's `lightSlice` to 0.
   - Record up to 8 slices of the inactive buffer: for each, set `p.lightGrid/lightInfo`, `ctx->UpdateSubresource(constants.p, …)` (same pattern as `bakeStrip`, `:243`), bind the slice RTV, `PSSetShader(lightSlice)`, `Draw(3,0)`, unbind target.
   - When slice 63 completes, mark the swap pending. Do not read `light[...]` as SRV while it is an RTV in the same draw; switch bindings only for subsequent passes.
2. Before the March/Orbit draw (`:494-503`), set `p.lightInfo.w = lightReady[active] ? 1 : 0`; bind `light[active].read.p` at `t16` (or leave unbound; reads return 0 and the shader gates on `lightInfo.w`). Unbind `t16` after the draw.
3. Commit `lightSlice/lightReady/active/lightKey` only after `ExecuteCommandList` (`:531`) in the same "pending copy" pattern as the weather schedule (`:414-419`, `:532-540`). On the failure branch in `drawEvent` (`:567-578`) discard pending progress.
4. In `shaders()` (reload) and when `usingEarth`/`coarse` flips (`:421-424`), invalidate both volumes.

**Verification:** status line suffix `light ready/64`; second frame after activation produces the swap; `--flags 0` unchanged.

### Task 1.5 — Sample the volume in `lighting()`

**Files:** `asvc.hlsl`

**Steps**

1. Replace the `optical()` call at `:646-647` and the probe block at `:676-687` with:

   ```hlsl
   float2 path; float cover = -1;
   if (lightInfo.w > 0 && lightGrid.w > 0) {
       float3 luv = (p - lightGrid.xyz) / lightGrid.w;
       float fade = 1 - smoothstep(.40, .49, max(abs(luv.x - .5), max(abs(luv.y - .5), abs(luv.z - .5))));
       if (fade > 0) {
           float4 L = lightVolume.SampleLevel(wrapLinear, luv, 0);
           path = L.rg; cover = L.b;
           if (fade < 1) {                   // outer shell: blend path with the current march
               float2 direct = optical(p, w, cell, 0, sunPhase, .3*smoothstep(1500,5500,distance/style.x));
               path = lerp(direct, path, fade);
           }
       }
   }
   if (cover < 0) {
       path = optical(p, w, cell, smoothstep(75000,240000,(length(eye.xyz)-eye.w)/style.x),
                      sunPhase, .3*smoothstep(1500,5500,distance/style.x));
   }
   ```

2. Keep the `sky` recess block but take `cover` from the volume when `cover >= 0`; otherwise run the existing two-probe code. The envelope (`smoothstep(.25,2,tau)`, distance fade) is unchanged. Use the volume `tau` for the `tau > .25` guard.
3. Replace the ground-bounce `density(below, …)` at `:696` only in Stage 2 (it needs the stored field).

**Verification:** `.build/render.exe --flags 1` and `--detail`; run `tests/check.py`; expected all assertions pass (lighting-dependent checks: `i==12/13` directional shading, `i==69/70` anvil shadow, `i==53/54` beams). Record MAE against baseline stills and the `--benchmark` deltas into `.build/stage1/`.

### Task 1.6 — Stage 1 gate and cleanup

- Gate: existing checks green; `--benchmark` `trace_ms` p95 over the sweep lower than baseline (target set from the measured Stage 1 numbers, report before/after in the commit message); a full 64³ rebuild costs ≤ 2 baseline frames of lighting work (measured with the new stamps).
- Make bit0 part of the built-in default mask (default = every stage that has passed its gate) so KSP runs the new path without configuration; `--flags 0` stays the absolute legacy baseline for A/B captures. Commit.
- Update `docs/technical-note.md` §"Orbital detail and flight cost" with one paragraph on the lighting volume.

**Kill criterion:** if `trace_ms` p95 does not drop, or a check regresses beyond retuning, stop and keep the procedural path.

---

## 7. Stage 2 — Stored density cascades

**Objective:** evaluate `density()` once per voxel into C0/C1; view and lighting samples read the cascades.

### Task 2.1 — Cascade resources and `DensitySlice` entry

**Files:** `native/renderer.cpp`, `asvc.hlsl`

**Steps**

1. Add `Volume field[2];` (64³ base level with `MipLevels = 7`, format `DXGI_FORMAT_R16G16_FLOAT`, one RTV per mip slice) and `int fieldSlice[2]; bool fieldReady[2]; float fieldKey[8]; float fieldOrigin[2][3];`. Mips are written explicitly by Task 2.2 — not with `GenerateMips`, which cannot max-pool the occupancy channel.
2. `DensitySlice` (all cascades are 64³ at base level):

   ```hlsl
   float4 DensitySlice(Raster r) : SV_Target {
       // fieldInfo.x = slice, .y = cascade, .z = fine flag
       float4 g = fieldInfo.y < .5 ? grid0 : grid1;
       float3 p = g.xyz + float3(r.uv.x, r.uv.y, (fieldInfo.x + .5) / 64.0) * g.w;
       Cell cell = emptyCell();
       float rho = density(p, altitude(p), weather(p), fieldInfo.z > .5, cell);
       return float4(rho, rho, 0, 1);
   }
   ```

3. Compile + validate the new entry (`shaders()` and `Validate()`).

### Task 2.2 — Mip chain pass

**Files:** `asvc.hlsl`, `native/renderer.cpp`

**Steps**

1. `FieldMips(Raster r) : SV_Target` — for each mip level `m` (bound to a slice RTV of that mip): `R = mean` of the 8 children at `m−1`, `G = max` of the 8 children. Draw one fullscreen triangle per slice of each mip (64+32+…+1 = 127 draws per cascade, recorded only on refresh frames; batch later if recording becomes the bottleneck).
2. Record the mip pass after the base slices complete, before publishing the cascade. (D3D11 `GenerateMips` only averages; the max-pool occupancy channel is the reason for the explicit pass.)

### Task 2.3 — Sample the cascades from the view and lighting paths

**Files:** `asvc.hlsl`

**Steps**

1. Add a sampler used by both the view and lighting fills:

   ```hlsl
   Texture3D<float4> fieldVolume0 : register(t17); // C0
   Texture3D<float4> fieldVolume1 : register(t18); // C1

   float storedDensity(float3 q, out float occupancy) {
       // pick C0 inside its box (blend across a 5% shell), else C1; return R, occupancy from G
   }
   ```

2. In `Volume()` replace `density(q, flightHeight(...), w, sampleT < 70000, cell)` at `:1401` and the sub-interval `density(x, …, true, cell)` at `:1409` with `storedDensity(q)` when `q` lies in a valid cascade; keep `density()` as the fallback outside the cubes.
3. In `lighting()` replace the two cone probes (`:683-684`) and the bounce lookup (`:696`) with `storedDensity` samples (cone smoothing is approximated by the volume's trilinear filter; record the visual delta).
4. In `LightSlice` replace `optical()`'s internal `density()` calls with `storedDensity`: `optical()` gains no signature change if a `#define`-free helper wrapper `fieldDensity(q, h, w, fine, cell)` is introduced and used by both `optical()` and the view loop; the procedural body stays for fallback. *(Design note: keep one call site per concept — a single `fieldDensity` dispatcher switching on `fieldInfo.w`/valid bits avoids two drifting copies.)*
5. Occupancy skip: in the primary march, query `fieldVolume1.SampleLevel(..., mipOccupancy)` at the interval midpoint; if `G < 1e-3`, skip the step's density samples.

**Verification:** run `.build/render.exe --flags 3`, `--detail`, `tests/check.py`; expected all pass.

### Task 2.4 — Diagnostic density comparison (`style.w == 6`)

**Files:** `asvc.hlsl`, `tests/render.cpp`, create `tests/check_field.py`

**Steps**

1. `Volume()` already has a density snapshot mode at `style.w == 5` (`:1231-1242`) that outputs `saturate(density)` over longitude/height. Add `style.w == 6` that evaluates the same grid through `storedDensity`. Both views share camera, weather and `style.z`.
2. `tests/render.cpp`: add a `--field` mode writing `.build/field-{stock,earth}-{5,6}.rgba` pairs (same camera setup as frames 80–87, one capture each).
3. `tests/check_field.py`: assert `MAE(field-5, field-6) < 0.03` (initial bound; tune once against the measured value) and `std(field-6) > 0.01`; save PNGs.

### Task 2.5 — Schedule cascades (fill, mips, publish)

**Files:** `native/renderer.cpp`

**Steps**

1. Reuse the Stage 1 anchor/key logic per cascade (C0 16 km, C1 64 km; pitch = extent/64; hysteresis 0.18·extent). C1 only refreshes when C0 refreshes; both write into inactive buffers and swap when complete.
2. Budget: 8 slices per cascade per frame (C0 + C1 together 16 slices/frame → 8 frames for a full rebuild). Record mip pass after base completion.
3. Bind `fieldVolume0/1` at `t17/t18` for the March/Orbit, `Accumulate`, `Resolve` (for the `z<128` droplet path, `:1758`) and `LightSlice` draws; `fieldInfo.w` carries the valid bits (bit0 = C0, bit1 = C1), `fieldInfo.x/.y/.z` are slice/cascade/fine only during a fill.
4. Ordering: when both a density refresh and a lighting refresh occur in one frame, record density slices + mips first, then lighting slices (which now read the cascades), then the view pass.

### Task 2.6 — Gate, decision point, cleanup

- Gate: all checks green; `--benchmark` p95 `trace_ms` and `light_ms` lower than Stage 1; new `--field` check passes; memory within the table in §3.7.
- Decision point — near detail: inspect `--near`, `--edge`, `--zoom` sequences and 1080p `detail` frames. If fine erosion is lost, choose one (recorded in the commit message): (a) blend procedural fine erosion (`sampleDensity`'s fine block, `asvc.hlsl:474-491`) back on top for `range < 1250`; (b) raise C0 to 96³; (c) accept.
- Keep bit1 for A/B; delete the procedural per-sample `density()` call from the view loop only after the gate; commit.

---

## 8. Stage 3 — Fixed internal resolution; retire the sparse history march

**Objective:** every frame traces the full `rw×rh` grid; history is optional AA. Cost no longer depends on camera stillness, and the reconstruction artifacts disappear.

### Task 3.1 — Remove sparse scheduling in `draw()`

**Files:** `native/renderer.cpp`

**Steps**

1. Delete the stride selection (`:446-471`) and the compact viewport (`:498-501`); remove `p.orbit[2] = stride` (`:471`). `March`/`Orbit` always draw at `rw×rh`.
2. `Accumulate()` (`:505-513`) still runs at `rw×rh`; keep the two-target history writes.
3. Keep `age`/`continues()`/`stillFrames` pause reuse (`:429-437`, `:472-480`).

### Task 3.2 — Simplify the shaders

**Files:** `asvc.hlsl`

**Steps**

1. `March()`: delete the stride position rewrite (`:1476-1481`).
2. `Volume()`: delete the `orbit.z < 2` guard around `lighting()` (`:1433`) — every lit sample calls `lighting()`.
3. `Accumulate()`: replace `:1530-1696` with the AA-only version:

   ```hlsl
   Result Accumulate(Raster r) {
       int2 pixel = int2(r.pos.xy);
       Result o;
       o.light = cloud.Load(int3(pixel, 0));
       o.guide = info.Load(int3(pixel, 0));
       if (temporal.x == 0) return o;             // first frame or after a cut
       // existing reprojection math: guide.z → previous frame uv (:1640-1662)
       // confidence from depth/range match and parallax (:1653-1668)
       float4 prior = history.SampleLevel(wrapLinear, uv, 0);
       float weight = confidence * min(temporal.x, old.w + 1) / (min(temporal.x, old.w + 1) + 1);
       o.light = lerp(o.light, prior, weight);
       o.guide.w = min(temporal.x, old.w + 1) * confidence;
       return o;
   }
   ```

   Delete `updateOffset` (`:1463`), `sampleHistory` (`:1494`), `previousShadow` (`:1514`), the neighbour `estimate`/`residual`/`support` reconstruction, `lo`/`hi` clamps and the `fresh` branches.
4. `Volume()`: the ground shadow is already recomputed each frame (`shadowAt` at `:1249`), so no shadow carry is needed in `Accumulate`.
5. `Resolve()`: delete the `lowBudget` widening (`:1796-1797`) and the `temporal.x` radius growth (`:1794`).
6. `Accumulate` keeps reading `history`/`ranges`; merge the two targets into one later if convenient.

**Verification:** `.build/render.exe --flags 7`, then all sequence modes; `py -3.12 tests/check_sequence.py`; `tests/check.py`. Expected: no assertion failures; sequence counters (`flashes`, `changes/frame`, band metrics) at or below the baseline — record the deltas.

### Task 3.3 — Gate and cleanup

- Gate: `--benchmark` p95 lower than Stage 2; the per-age trace variance collapses (fixed camera frames 0/2/5/8/19/26 show the same `trace_ms`); kill criterion applies.
- Delete the remaining stride branches (`orbit.z` tests in `March`/`Accumulate`/`Resolve`), the `orbit.z` slot, and the `fresh`/sparse-only helpers; retire bit2; commit.

---

## 9. Stage 4 — One field for distant deck, shells and orbit

Scope is set at milestone level; it starts only after Stages 1–3 pass. Expect to split it into two or three PR-sized chunks.

### Task 4.1 — Far cascade and distance LOD

- Add C2 (`64³`, 256 km, 4 km voxels, `fine=false`) as a third `fieldVolume`; select cascade by camera distance/footprint with blend shells.
- Replace `distantDeck()` (`asvc.hlsl:753`) with a cascade sampler and delete `lod`/`farBlend` (`:1263-1277`).

### Task 4.2 — Shells read the field

- `Orbit()` (`:998`) reads coverage/top from coarse cascade mips (trilinear, occupancy) in place of `bankProfile`/`atlas`/`hemisphere`/`earthBank`/`formations` (`:958`, `:895`, `:935`, `:924`). Keep Earth shading and the limb veil (`:1175-1192`) as functions of the field-derived coverage.
- Delete the `orbit.x` blend in `March()` (`:1483-1487`); one trace path serves flight and orbit.
- Keep `transmission`/`sunMap` (`:572`, `renderer.cpp:483`) until Task 4.3.

### Task 4.3 — Ground shadows and sun shafts from the field

- `shafts()` (`:800`) and `shadowAt()` (`:614`) read the lighting/transmittance cascade in place of the 2D `sunMap`; retire the `Transmission` pass and `sunlight` target when parity is shown.

### Gate

`check.py` orbit assertions (frames 90–103), `--transition`, `--limb`, `--zoom`, `--climb`, `--uhd`; the handoff/flicker counters must drop against baseline. Kill criterion applies; if it fails, keep Stage 3 and stop.

---

## 10. Stage 5 — STBN sampling experiment (bounded)

**Objective:** test spatiotemporal blue noise as the per-pixel sampling source (analysis follow-up). Bounded: keep only if it lowers the minimum acceptable step count at equal artifact rates.

### Task 5.1 — Own STBN generator (license-clean)

- NVIDIA's SDK (`NVIDIAGameWorks/SpatiotemporalBlueNoiseSDK`) is non-commercial; this repository is MIT. Implement the published algorithm (3D void-and-cluster scalar variant) in `tools/bake_stbn.py`, seeded and deterministic; emit `stbn.raw` (128×128×64, R8, 1 MiB), baked and shipped like `billow.raw` (`build.py:83-87`, `:101`).
- Optional `tests/check_stbn.py`: tile-spectrum sanity (blue in XY and Z per slice), uniform histogram.

### Task 5.2 — Sampling

- `Renderer::init`: create `DXGI_FORMAT_R8_UNORM` 3D texture, bind `Texture3D<float> stbn : register(t19)`; **point sampling only** (`stbn.Load(int4(x & 127, y & 127, slice & 63, 0))`).
- `Volume()` (`:1278-1307`): replace the two hash-based values (`jitter`, `phase`) with two independent STBN sequences; index the slice by the pixel's actual sample count (frame counter mod 64 after Stage 3; no sparse refresh).
- `optical()` (`:518`): replace the golden-ratio probe offset only if the far-field fallback remains after Stage 4.

### Gate

`--benchmark` at 32/48 steps and the sequence counters: equal or lower artifacts at fewer steps than baseline; otherwise drop the stage and leave a note in `docs/technical-note.md`.

---

## 11. Files likely to change

| File | Stages | Nature |
| --- | --- | --- |
| `GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl` | 1–5 | new entry points (`LightSlice`, `DensitySlice`, `FieldMips`), `lighting()`/`Volume()`/`Accumulate()`/`Resolve()`/`Orbit()` rewrites, deleted sparse helpers |
| `native/renderer.cpp` | 0–4 | `Volume` resources, pass scheduling, `Params` tail, `Configure`, stride removal, `Validate`/`shaders` entries |
| `tests/render.cpp` | 0–2 | `--flags`, `--field` mode, extra benchmark stamps |
| `tests/check.py`, `tests/check_sequence.py` | 0–4 | (mostly unchanged thresholds; baseline-relative metrics) |
| `tests/check_weather_frozen.py` (new) | 0 | weather-freeze guard |
| `tests/check_field.py` (new) | 2 | stored-vs-procedural density comparison |
| `tools/bake_stbn.py` (new), `build.py` | 5 | STBN asset |
| `docs/technical-note.md` | 1–5 | update "Orbital detail and flight cost" and "Remaining work" |

Frozen throughout: `native/weather.h`, `native/earth.h`, `tools/weather/**`, `tools/bake.py`, `src/asvc.cs`.

## 12. Tests and validation

Run from the repository root in the `-ds` worktree:

```bash
# rebuild harness (Task 0.1) then:
.build/render.exe --flags 0            # legacy path: must equal baseline
.build/render.exe --flags 31           # every stage enabled (bits 0-4)
.build/render.exe --detail             # 1080p detail triplets
.build/render.exe --benchmark          # per-phase GPU ms (sun/trace/history/composite [+ light/field])
.build/render.exe --sweep              # step-budget sweep
for mode in --sequence --limb --wind --near --grazing --edge --shadow --zoom --transition --climb; do
  .build/render.exe "$mode"
done
py -3.12 tests/check.py
py -3.12 tests/check_sequence.py
py -3.12 tests/check_weather_frozen.py
py -3.12 tests/check_field.py          # from Stage 2 on
```

Acceptance for the branch as a whole:

1. Every existing assertion in `tests/check.py`, `tests/check_sequence.py` (and `tests/check_earth.py` when the Earth atlas is available via `python build.py --earth-preview --test`) passes with the new path as the default.
2. `--benchmark` 95th-percentile of (trace + lighting) below the `d7a652b` baseline on the fixed sweep; per-age cost flat after Stage 3.
3. Sequence artifact counters at or below baseline when compared in `.build/stage*/`.
4. Weather-freeze guard green at every commit; `tests/weather.py`, `tests/climate.py` unchanged and green.
5. VRAM within the §3.7 table (verify with the D3D11 debug layer in the harness if available, or by the creation log).

## 13. Risks and mitigations

| Risk | Why | Mitigation |
| --- | --- | --- |
| Coarse lighting softens shadow edges | 500 m voxels vs current 57–2400 m probe strides | compare in `detail` and sequence captures; raise to 96³ or add a finer near lighting grid only if a check regresses; the outer shell blends to procedural |
| Cascade seams / popping when the anchor moves | snap steps and box edges | lattice-snapped anchor with hysteresis; blend shell in the overlap; gate on `--zoom`, `--climb`, `--transition` |
| Fill cost spikes | 64³ slices per rebuild | 8-slice budget, double-buffered publish; measure with new stamps; incremental slab reuse later |
| Partial update visible after a failed recording | deferred command list | pending-copy commit after `ExecuteCommandList`; `drawEvent` failure path discards progress |
| Weather bindings differ between modes | procedural `weatherAt` vs Earth `layers/state` at `t12–15`; `prepareWeather` only runs when `orbit[0] > 0` | issue fill passes after the same binding block the view pass uses; fill reads only `weather()` and the current `t8/t9` or `t12–15` bindings; test both stock and Earth captures |
| `orbit`/`temporal` overloading | `orbit.z` = stride/bake phase, `temporal.w` gates Earth mode inside `weather()` | never use `orbit`/`temporal` for new state; append dedicated constants; do not run fill passes with bake values in the view constants |
| Float interpolation differences | volume trilinear vs direct procedural evaluation | thresholds re-baselined from the pinned corpus only with recorded evidence; `--detail` MAE vs 160-step reference stays < 8 |
| Shader reload leaves stale volumes | `shaders()` recompiles | invalidate volumes + `epoch` + `age` in `shaders()` |
| Scope creep into weather | sharing code tempts edits to `weather()` | `check_weather_frozen.py` guard; frozen list in §2 |
| STBN licensing | NVIDIA SDK is non-commercial | own generator; runtime texture is plain data |

## 14. Open questions for the owner

1. **Source WIP first?** The source worktree has uncommitted changes (8 modified files including `native/renderer.cpp`, `src/asvc.cs`, `asvc.hlsl`, plus untracked `docs/performance.md`). This branch is cut from `d7a652b`; if that work lands on `main` first, line references here shift and the plan should be rebased before Stage 1 starts.
2. **In-game A/B switch:** is the native-only `Configure(int)` switch sufficient for testing, or do you want a `home.cfg`/`rss.cfg` key (which requires growing `frame[36]` to `frame[40]` and touching `src/asvc.cs`)?
3. **Branch extent:** should this branch stop after Stage 3 (lighting volume + cascades + fixed grid) with Stage 4 (orbit/shell unification) as a follow-up branch, or carry all stages?
4. **Near-detail policy** if C0 at 250 m softens sub-voxel erosion (Task 2.6): procedural erosion on top, finer C0, or accept — decide from the Stage 2 captures.
5. **VRAM ceiling:** confirm the 32 MiB incremental budget from `docs/technical-note.md:136` still applies to the stored field (planned usage ≈ 7 MiB through Stage 3).

---

## Appendix A — New frame constants

Appended to `cbuffer Frame` / `struct Params` after `orbit` (the submit prefix and `frame[36]` are untouched):

| Name | Type | Meaning |
| --- | --- | --- |
| `lightGrid` | float4 | xyz = lighting grid min corner (weather frame, metres), w = cube extent |
| `lightInfo` | float4 | fill: x = slice index, y = 1/N, z = N. View: w = 1 when a complete lighting volume is bound at `t16`, else 0 |
| `grid0` | float4 | C0: xyz = min corner, w = extent |
| `grid1` | float4 | C1: xyz = min corner, w = extent (C2 gets `grid2` in Stage 4) |
| `fieldInfo` | float4 | fill/DensitySlice: x = slice index, y = cascade, z = fine flag. View: w = valid mask (bit0 C0, bit1 C1, bit2 C2) |

Texture slots: `t16` lighting volume, `t17` C0, `t18` C1, (`t19` C2 in Stage 4, `t20` STBN in Stage 5). `t0–t15` keep their current meanings. Sampler `s0` (`wrapLinear`) serves all 3D volumes.

## Appendix B — Analysis references

- Hermes session `local-a9897abe176b92d480ab0f57b1c5593a4610e4622bac288265c50c6df73b8b56`, *"Evaluate superior reconstruction architecture"*: (1) cascaded 3D density grids with mips and occupancy, (2) lighting as its own pass (sun transmittance, ambient, multiple scattering) fed by the field, (3) fixed low-resolution integration with occupancy skipping and optional temporal AA, (4) one weather implementation (deferred), (5) slow reference renderer and fixed corpus (existing harness). Staged introduction: lighting volume → coarse density grid → removal of the history-dependent sparse march.
- STBN follow-up in the same session: portable D3D11 3D-texture sampling (point filtering), advance the temporal index by each pixel's actual sample count, independent sequences per decision, NVIDIA SDK license is non-commercial while this repository is MIT.
- VRAM figures confirmed independently for this plan: 64³ RGBA16F = 2.00 MiB (+mips 2.29); 64³ RG16F = 1.00 MiB (+mips 1.14); 96³ RG16F = 3.38 MiB (+mips 3.86); 128×128×64 R8 = 1.00 MiB.
