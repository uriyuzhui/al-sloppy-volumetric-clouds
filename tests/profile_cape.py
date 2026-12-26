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
# Match exact sites and counts. A renderer change must not silently invalidate a probe.
PROBES = {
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


def inspect(reference, frames, output, name):
    rows = []
    for track in ("low", "spin", "turn", "grazing800"):
        a, b = read(reference, track, "set"), read(frames, track, "set")
        delta = np.abs(a.astype(np.int16) - b)
        tile = worst_tile(delta)
        rows.append((track, [a[tile].copy(), b[tile].copy(),
                             np.minimum(delta[tile]*4, 255).astype(np.uint8)]))
    panel(output / f"{name}.png", f"Cape   /   {name} probe",
          "1440p   |   32 steps, divisor 2   |   Settled 1:1 crops at maximum mean RGB change",
          ["Production shader", "Diagnostic shader", "Absolute difference  /  4x"], rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path(".build"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--probes", nargs="+", choices=PROBES, default=list(PROBES))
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
            if name in PROBES:
                inspect(reference, frames, output, name)
            if name != "reference":
                shutil.rmtree(frames)


if __name__ == "__main__":
    main()
