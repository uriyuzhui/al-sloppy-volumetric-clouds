"""Profile isolated shader changes on the annual Cape replay. Never stage these shaders."""
import argparse
import csv
import shutil
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np

from compare_cape import read, timings, worst_tile
from panels import panel


SHADER = Path("GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl")

# One entry per camera ray. The first four probes cover at least 1.04 km
# at unit scale. Store only the suffix, including its remote shadow term.
REUSE = """
        if (i == 4 && receiver >= 2000*style.x) {
            float delta = receiver - tail.x;
            // Cape's inclined 32-step deck ladder often spans 540 m per
            // interval. Widen only at range, to 1/3 of the next sun stride.
            float limit = lerp(180,420,smoothstep(8000,24000,receiver/style.x));
            [branch] if (tail.x >= 0 && delta >= 0 && delta <= limit*style.x &&
                         abs(total*layer.w - tail.y) < .10) {
                return float2(min(5,total*layer.w + tail.z),remote*layer.w + tail.w);
            }
            prefix = float2(total, remote);
        }
"""

# Above both decks, only convection can contribute. Defer the odd probe's
# weather fetch rather than shifting it to the following even probe.
BOUND = """
        if (i >= 3) {
            if (i & 1) pending = q;
#ifdef ASVC_REPLAY
            if (h >= 1.431) {
                float3 pos = normalize(flightAdvectLow(q))*(eye.w/(19500*style.x));
                float3 tile = floor(pos+float3(.39,.62,.12));
                bool inactive = all(tile == cell.tile) && cell.energy >= 0 && cell.energy < .10;
                float3 centre = tile+.5-float3(.39,.62,.12);
                // convection() offsets each coordinate by at most .12.
                float3 gap = max(abs(pos-centre)-.121,0);
                [branch] if (inactive || dot(gap,gap) > .141 || options.w <= layer.y) {
                    dist += stride;
                    stride = min(stride*2.18,2400*style.x);
                    continue;
                }
            }
#endif
            [branch] if (any(pending != 0)) w = weather(pending);
            pending = 0;
        }
"""

# Match exact sites and counts. A renderer change must not silently invalidate a probe.
PROBES = {
    "reuse": [
        ("float phase, float jitterWeight)", "float phase, float jitterWeight, float receiver, inout float4 tail)", 1),
        ("[loop] for (int i=0; i<15; ++i) {",
         "float2 prefix = -1;\n    [loop] for (int i=0; i<15; ++i) {" + REUSE, 1),
        ("return float2(min(5,total*layer.w),remote*layer.w);",
         "if (prefix.x >= 0 && total*layer.w < 5) "
         "tail = float4(receiver, prefix.x*layer.w, (float2(total,remote)-prefix)*layer.w);\n"
         "    return float2(min(5,total*layer.w),remote*layer.w);", 1),
        ("float2 path = optical(p, w, cell, orbit.x, phase, .3);",
         "float4 unusedTail = -1;\n    float2 path = optical(p, w, cell, orbit.x, phase, .3, -1, unusedTail);", 1),
        ("Cell cell, float sunPhase)", "Cell cell, float sunPhase, inout float4 tailDepth)", 1),
        ("sunPhase,.3*smoothstep(1500,5500,geomDist/style.x));",
         "sunPhase,.3*smoothstep(1500,5500,geomDist/style.x),geomDist,tailDepth);", 1),
        ("float3 radiance = 0;", "float3 radiance = 0;\n    float4 tailDepth = -1;", 1),
        ("litHit,cell,sunPhase);", "litHit,cell,sunPhase,tailDepth);", 1),
    ],
    "bound": [
        ("[loop] for (int i=0; i<15; ++i) {", "float3 pending = 0;\n    [loop] for (int i=0; i<15; ++i) {", 1),
        ("if (i>=3 && (i&1)==1) w = weather(q);", BOUND, 1),
    ],
    # Keep a nonzero depth so the skylight and ground-return branches remain
    # eligible even when the direct sun march is removed.
    "optical": [
        ("float2 direct = optical(p,w,cell,orbit.x,",
         "float2 direct = true ? float2(1,0) : optical(p,w,cell,orbit.x,", 1),
    ],
    "lighting": [
        ("radiance = lighting(ql,hl,wl,mu,airPath,litHit,cell,sunPhase);", "radiance = .75;", 1),
    ],
    "refine": [("if (backBracket || midRefine)", "if (false)", 1)],
    "detail": [("bool needFine = transmission>.15;", "bool needFine = false;", 1)],
    "weather": [
        ("float4 wa = weather(p+d*start), wb = wa;",
         "float4 wa = weather(p+d*start), wb = weather(p+d*end);", 1),
        ("float ta = start, tb = start;", "float ta = start, tb = end;", 1),
        ("if (weatherBlend>0)", "if (false)", 1),
    ],
    "wind": [("pL = flightAdvectLow(p);", "pL = p;", 2),
             ("pM = flightAdvectMid(p);", "pM = p;", 1)],
}


def variant(source, name):
    if name in ("reference", "repeat"):
        return source
    for old, new, count in PROBES[name]:
        if source.count(old.encode()) != count:
            raise ValueError(f"Review {name} probe against current shader at {old}")
        source = source.replace(old.encode(), new.encode())
    return source


def run(build, output, source, name, frames):
    log = output / f"{name}.log"
    with TemporaryDirectory(dir=output) as temp:
        work = Path(temp)
        (work / SHADER).parent.mkdir(parents=True)
        (work / SHADER).write_bytes(variant(source, name))
        (work / ".build").mkdir()
        shutil.copyfile(build / "billow.raw", work / ".build/billow.raw")
        args = [build / "replay_atlas.exe", build / "replay/earth_1962_1963.asvr", name,
                "--cape-motion", "--res", "2560x1440", "--steps", "32", "--divisor", "2",
                "--shader-cache", build / "shader_cache", "--out-dir", frames]
        with log.open("wb") as stream:
            subprocess.run(args, cwd=work, check=True, stdout=stream, stderr=subprocess.STDOUT)
    return timings(log)


def inspect(reference, frames, output, name, tracks):
    rows = []
    important = ("low", "spin", "turn", "grazing800")
    worst = {}
    with (output / f"{name}_errors.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["track", "state", "mae", "peak_channel", "changed_pixels", "worst_tile_mae"])
        for track in tracks:
            for state in ("live", "set"):
                a, b = read(reference, track, state), read(frames, track, state)
                delta = np.subtract(a, b, dtype=np.int16)
                np.abs(delta, out=delta)
                peak = delta.max()
                # For exact matches the first tile is often just sky.
                tile = worst_tile(delta) if peak else np.s_[630:810, 1120:1440]
                score = delta[tile].mean()
                changed = np.count_nonzero(delta.any(axis=2)) if peak else 0
                writer.writerow([track, state, delta.mean(), peak, changed, score])
                new_worst = score > worst.get(state, (0,))[0]
                if track not in important and not new_worst:
                    continue
                diff = np.minimum(delta[tile]*4, 255).astype(np.uint8)
                row = (f"{track}\n{state}", [a[tile].copy(), b[tile].copy(), diff])
                if track in important:
                    rows.append(row)
                if new_worst:
                    worst[state] = score, track, row
    rows.extend(row for _, track, row in worst.values() if track not in important)
    panel(output / f"{name}.png", f"Cape   /   {name} probe",
          "1440p   |   32 steps, divisor 2   |   1:1 worst RGB tiles   |   live = moving, set = settled",
          ["Production shader", "Repeat" if name == "repeat" else "Diagnostic shader",
           "Absolute difference  /  4x"], rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path(".build"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--probes", nargs="+", choices=PROBES,
                        default=["optical", "lighting", "refine", "detail", "weather", "wind"],
                        help="P4a cost probes by default. Select reuse and bound for P4b.")
    args = parser.parse_args()
    if len(set(args.probes)) != len(args.probes):
        parser.error("Each probe can only be requested once per output directory")
    build, output = args.build.resolve(), args.output.resolve()
    source = (Path(__file__).resolve().parents[1] / SHADER).read_bytes()
    for name in args.probes:
        variant(source, name)
    output.mkdir(parents=True, exist_ok=False)
    with TemporaryDirectory(dir=output) as temp, (output / "profile.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["probe", "track", "mean_ms", "p95_ms", "march_ms", "lag_p99", "march_saved_ms"])
        reference = Path(temp) / "reference"
        for name in ["reference", *args.probes, "repeat"]:
            print(name, flush=True)
            frames = Path(temp) / name
            frames.mkdir()
            data = run(build, output, source, name, frames)
            if name == "reference":
                baseline = data
            if data.keys() != baseline.keys():
                raise ValueError(f"Track mismatch in {name}")
            for track, values in data.items():
                writer.writerow([name, track, *values, baseline[track][2] - values[2]])
            f.flush()
            if name != "reference":
                inspect(reference, frames, output, name, data)
                shutil.rmtree(frames)


if __name__ == "__main__":
    main()
