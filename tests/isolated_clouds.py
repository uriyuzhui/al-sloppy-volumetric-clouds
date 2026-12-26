"""Write uniform ASVR v2 scenes on CPU. Rendering requires explicit --render."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / ".build/deps"), str(ROOT / "tools")]
import asvr_pack

np = asvr_pack._ensure_np()
OUT = ROOT / ".build/runs/isolation"
# Water paths are grid means in g/m². ASVR stores square roots in kg/m².
# Cumulus is the residual low weight, including in mixed scenes.
def column(low=0, mid=0, high=0, *, closed=0, open_cell=0, street=0,
           base=900, top=1800, cape=0, connected=0, rain=0, wind=9,
           liquid=0, ice=0):
    if min(closed, open_cell, street) < 0 or closed + open_cell + street > 1:
        raise ValueError("Invalid low regime mixture")
    if not (0 <= liquid <= 1000 and 0 <= ice <= 1000):
        raise ValueError("Water path exceeds ASVR range")
    return {
        "layers": (low, mid, high, (liquid/1000)**.5),
        "state": ((ice/1000)**.5, cape, .5+wind/64, .5),
        "sem": (closed, open_cell, street, connected),
        "vert": (base/3000, top/4500, connected, int(high > 0)),
        "aux": (.78, .59, .92, rain),
        "thermo": (.66, .67, .55, .5),
    }


CASES = {
    "clear": column(),
    "closed": column(.94, closed=1, base=450, top=1350, liquid=55),
    "open": column(.54, open_cell=1, liquid=27),
    "streets": column(.54, street=1, liquid=27),
    "cumulus": column(.54, liquid=27),
    "cu-thin": column(.54, liquid=6),
    "cu-wet": column(.54, liquid=48),
    "cu-sparse": column(.27, liquid=16),
    "cu-mixed": column(.54, closed=.13, open_cell=.15, street=.06, liquid=27),
    "cu-developing": column(.36, top=2450, cape=.12, liquid=32),
    "congestus": column(.54, top=4000, cape=.16, liquid=65),
    "altocumulus": column(mid=.44, liquid=31, ice=6),
    "altostratus": column(mid=.94, liquid=50, ice=28),
    "cirrus": column(high=.75, ice=7),
    "dry-control": column(.69, .78, base=420, top=2000, liquid=82, ice=16),
    "rain-shield": column(.69, .78, base=420, top=2000, rain=1, liquid=82, ice=16),
    "towers": column(1, connected=1, cape=.95, liquid=103, ice=60),
}


def write_scene(name, values):
    # Two identical frames exercise normal replay blending, with no tracked
    # cyclone records or optical flow. Winds still provide shear and direction.
    maps = {k: [np.full((90, 180), c, np.float32) for c in channels]
            for k, channels in values.items()}
    path = OUT / (name + ".asvr")
    sizes = {k: (180, 90) for k in maps}
    asvr_pack.write_asvr_v2(path, sizes, [maps, maps], [[], []], 21600, True, "zlib")
    return path


def render(exe, path, body, closure):
    name = path.stem
    folder = OUT / body / (name if closure is None else f"{name}-{closure:g}")
    folder.mkdir(exist_ok=True, parents=True)
    cmd = [exe, path, name, "--towers-only" if name == "towers" else "--isolated",
           "--shader-cache", ROOT / ".build/shader_cache", "--out-dir", folder,
           "--res", "1280x720"]
    if body == "kerbin":
        cmd.append("--kerbin")
    if closure is not None:
        cmd.extend(["--closure", str(closure)])
    with (folder / "run.log").open("w") as log:
        subprocess.run(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
    from PIL import Image
    poses = ["base", "side", "bank", "summit", "overhead", "ice"]
    if name == "towers":
        poses.extend(f"cell{i:02d}" for i in range(12))
    for pose in poses:
        raw = (folder / (pose + ".rgba")).read_bytes()
        Image.frombytes("RGBA", (1280, 720), raw).convert("RGB").save(folder / (pose + ".png"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--render", action="store_true", help="run D3D11 after writing scenes")
    parser.add_argument("--exe", type=Path, default=ROOT / ".build/replay_atlas.exe")
    parser.add_argument("--body", choices=["kerbin", "rss", "both"], default="both")
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--output", type=Path, default=OUT)
    args = parser.parse_args()
    OUT = args.output.resolve()
    OUT.mkdir(parents=True, exist_ok=True)
    for name in args.case or CASES:
        path = write_scene(name, CASES[name])
        print(path.name, flush=True)
        if args.render:
            for body in (["kerbin", "rss"] if args.body == "both" else [args.body]):
                for strength in ([0, .6, 1] if name == "closed" else [None]):
                    render(args.exe, path, body, strength)
