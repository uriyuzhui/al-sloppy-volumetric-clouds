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
# Only one low regime weight is nonzero. Cumulus is the residual weight.
def column(low=0, mid=0, high=0, *, closed=0, open_cell=0, street=0,
           base=900, top=1800, cape=0, connected=0, rain=0, wind=9):
    return {
        "layers": (low, mid, high, .62 if low or mid else 0),
        "state": (.55 if high else 0, cape, .5+wind/64, .5),
        "sem": (closed, open_cell, street, connected),
        "vert": (base/3000, top/4500, connected, int(high > 0)),
        "aux": (.78, .59, .92, rain),
        "thermo": (.66, .67, .55, .5),
    }


CASES = {
    "clear": column(),
    "closed": column(.94, closed=1, base=450, top=1350),
    "open": column(.54, open_cell=1),
    "streets": column(.54, street=1),
    "cumulus": column(.54),
    "congestus": column(.54, top=4000, cape=.16),
    "altocumulus": column(mid=.44),
    "altostratus": column(mid=.94),
    "cirrus": column(high=.75),
    "dry-control": column(.69, .78, base=420, top=2000),
    "rain-shield": column(.69, .78, base=420, top=2000, rain=1),
    "towers": column(1, connected=1, cape=.95),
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
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    for name in args.case or CASES:
        path = write_scene(name, CASES[name])
        print(path.name, flush=True)
        if args.render:
            for body in (["kerbin", "rss"] if args.body == "both" else [args.body]):
                for strength in ([0, .6, 1] if name == "closed" else [None]):
                    render(args.exe, path, body, strength)
