"""Write controlled ASVR v2 scenes on CPU. Rendering requires explicit --render."""
import argparse
from itertools import product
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
           base=900, top=1800, cape=0, connected=0, rain=0, wind=(9, 0), upper=(28, 9),
           liquid=0, ice=0):
    if min(closed, open_cell, street) < 0 or closed + open_cell + street > 1:
        raise ValueError("Invalid low regime mixture")
    if not (0 <= liquid <= 1000 and 0 <= ice <= 1000):
        raise ValueError("Water path exceeds ASVR range")
    return {
        "layers": (low, mid, high, (liquid/1000)**.5),
        "state": ((ice/1000)**.5, cape, .5+wind[0]/64, .5+wind[1]/64),
        "sem": (closed, open_cell, street, connected),
        "vert": (base/3000, top/4500, connected, int(high > 0)),
        "aux": (.5+upper[0]/100, .5+upper[1]/100, .92, rain),
        "thermo": (.66, .67, .55, .5),
    }


def thermal(top=2450, liquid=32, wind=(0, 0), upper=(0, 0)):
    # Controlled base and crown velocities in m/s, east then north.
    return column(.36, top=top, cape=.12 if top == 2450 else 0, liquid=liquid,
                  wind=wind, upper=upper)


CASES = {
    "clear": column(),
    "closed": column(.94, closed=1, base=450, top=1350, liquid=55),
    "closed-crosswind": column(.94, closed=1, base=450, top=1350, liquid=55, wind=(-12, 15)),
    "closed-margin": column(.63, closed=.82, open_cell=.12, base=450, top=1350, liquid=55),
    "open": column(.54, open_cell=1, liquid=27),
    "open-crosswind": column(.54, open_cell=1, liquid=27, wind=(-12, 15)),
    "open-mixed": column(.54, closed=.08, open_cell=.48, street=.22, liquid=27),
    "streets": column(.54, street=1, liquid=27),
    "streets-ne": column(.54, street=1, liquid=27, wind=(8, 8)),
    "streets-n": column(.54, street=1, liquid=27, wind=(0, 9)),
    "streets-se": column(.54, street=1, liquid=27, wind=(9, -9)),
    "streets-calm": column(.54, street=1, liquid=27, wind=(0, 0)),
    "streets-crosswind": column(.54, street=1, liquid=27, wind=(-12, 15)),
    "cumulus": column(.54, liquid=27),
    "cu-crosswind": column(.54, liquid=27, wind=(-12, 15)),
    "cu-thin": column(.54, liquid=6),
    "cu-wet": column(.54, liquid=48),
    "cu-sparse": column(.27, liquid=16),
    # Residual cumulus near the thermal midpoint, with partial open rims.
    "three-way": column(.54, closed=.10, open_cell=.34, street=.06, liquid=27),
    "cu-mixed": column(.54, closed=.13, open_cell=.15, street=.06, liquid=27),
    "cu-developing": column(.36, top=2450, cape=.12, liquid=32),
    "single-cu": thermal(),
    "single-cu-flat": thermal(1320, 10),
    "single-cu-cone": thermal(1710, 18),
    "single-cu-east": thermal(wind=(14, 0), upper=(14, 0)),
    "single-cu-east-shear": thermal(wind=(14, 0), upper=(19, 0)),
    "single-cu-north-shear": thermal(wind=(0, 14), upper=(0, 19)),
    "congestus": column(.54, top=4000, cape=.16, liquid=65),
    "altocumulus": column(mid=.44, liquid=31, ice=6),
    "altostratus": column(mid=.94, liquid=50, ice=28),
    "cirrus": column(high=.75, ice=7),
    "dry-control": column(.69, .78, base=420, top=2000, liquid=82, ice=16),
    "rain-shield": column(.69, .78, base=420, top=2000, rain=1, liquid=82, ice=16),
    "towers": column(1, connected=1, cape=.95, liquid=103, ice=60),
    "tower-deck": column(.78, closed=1, base=600, top=1210, liquid=15),
}


def write_scene(name, values, *, output_dir=None):
    # Two identical frames exercise normal replay blending, with no tracked
    # cyclone records or optical flow. Winds still provide shear and direction.
    width, height = (1440, 720) if name == "tower-deck" else (180, 90)
    maps = {k: [np.full((height, width), c, np.float32) for c in channels]
            for k, channels in values.items()}
    if name == "tower-deck":
        # At UT 0 the nearest Kerbin storm tile is centred ~25 km NE.
        # Only its source is convective. The flanks extend over stable
        # weather, where skipping on local stability would clip the tower.
        lon = (np.arange(width) + .5) * 360/width - 180
        lat = 90 - (np.arange(height) + .5) * 180/height
        core = (lon[None, :] - 1.81)**2 + (lat[:, None] - 1.52)**2 < .225**2
        for key, channels in maps.items():
            for channel, value in zip(channels, CASES["towers"][key]):
                channel[core] = value
    path = (OUT if output_dir is None else output_dir) / (name + ".asvr")
    sizes = {k: (width, height) for k in maps}
    asvr_pack.write_asvr_v2(path, sizes, [maps, maps], [[], []], 21600, True, "zlib")
    return path


def render(exe, path, body, closure, edge_strength=None, seed=None, lobes=None, density=None,
           *, software=False, soft_mix=False):
    name = path.stem
    folder = OUT / body / (name if closure is None else f"{name}-{closure:g}")
    single = name.startswith("single-cu")
    controls = []
    for option, label, value in (("--cu-seed", "seed", seed), ("--edge-strength", "edge", edge_strength),
                                 ("--cu-lobes", "lobes", lobes), ("--cu-density", "density", density)):
        if value is not None:
            folder /= f"{label}-{value:g}" if isinstance(value, float) else f"{label}-{value}"
            controls.extend([option, str(value)])
    folder.mkdir(exist_ok=True, parents=True)
    modes = {"towers": "--towers-only", "tower-deck": "--tower-deck"}
    mode = "--single-cu" if single else modes.get(name, "--isolated")
    size = (1536, 960) if single else (1280, 720)
    cmd = [exe, path, name, mode,
           "--shader-cache", ROOT / ".build/shader_cache", "--out-dir", folder,
           "--res", "%dx%d" % size]
    if single:
        cmd.extend(["--steps", "140", "--divisor", "1"])
        cmd.extend(controls)
    if body == "kerbin":
        cmd.append("--kerbin")
    if soft_mix:
        cmd.append("--soft-mix")
    if software:
        cmd.append("--software")
    if closure is not None:
        cmd.extend(["--closure", str(closure)])
    with (folder / "run.log").open("w") as log:
        subprocess.run(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
    from PIL import Image
    poses = ["base", "side", "bank", "summit", "overhead", "ice"]
    if name == "cumulus" or name.startswith("cu-"):
        cmd[cmd.index("--isolated")] = "--cu-field"
        with (folder / "field.log").open("w") as log:
            subprocess.run(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
        poses.extend(["over", "north", "south", "road", "elevated"])
    if single:
        poses = ["front", "quarter", "profile", "back", "reverse", "top", "down", "up"]
    if name == "towers":
        poses.extend(["runway", "cross", "sunlit", "plan"])
        poses.extend(f"cell{i:02d}" for i in range(12))
    if name == "tower-deck":
        poses = ["flank", "wide", "high"]
    for pose in poses:
        raw = (folder / (pose + ".rgba")).read_bytes()
        Image.frombytes("RGBA", size, raw).convert("RGB").save(folder / (pose + ".png"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--render", action="store_true", help="run D3D11 after writing scenes")
    parser.add_argument("--software", action="store_true",
                        help="render on the CPU using the D3D11 WARP driver (implies --render)")
    parser.add_argument("--soft-mix", action="store_true", help="render with weakLayerCut mode 3")
    parser.add_argument("--exe", type=Path, default=ROOT / ".build/replay_atlas.exe")
    parser.add_argument("--body", choices=["kerbin", "rss", "both"], default="both")
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--output", type=Path, default=OUT)
    parser.add_argument("--cu-seed", type=int, action="append",
                        help="single-cu shape seed, repeat for more shapes (0 reproduces original)")
    parser.add_argument("--cu-lobes", type=int, choices=range(1, 8), action="append",
                        help="override active crown count for single-cu")
    parser.add_argument("--cu-density", type=float, action="append",
                        help="override single-cu extinction multiplier (0.1 to 2)")
    parser.add_argument("--edge-strength", type=float, action="append",
                        help="single-cu rim strength from 0 (soft) to 1 (sharp), repeat to compare")
    args = parser.parse_args()
    args.render = args.render or args.software
    if args.render and args.body == "rss" and args.case and "tower-deck" in args.case:
        parser.error("tower-deck uses Kerbin storm tile coordinates")
    if args.cu_seed or args.edge_strength or args.cu_lobes or args.cu_density:
        if not args.render or not args.case or not all(x.startswith("single-cu") for x in args.case):
            parser.error("cumulus controls require --render and single-cu cases")
        if any(not .1 <= x <= 2 for x in args.cu_density or []):
            parser.error("--cu-density must be between 0.1 and 2")
        if any(not 0 <= x <= 4294967295 for x in args.cu_seed or []):
            parser.error("--cu-seed must be an unsigned 32-bit integer")
        if any(not 0 <= x <= 1 for x in args.edge_strength or []):
            parser.error("--edge-strength must be between 0 and 1")
    if args.soft_mix and not args.render:
        parser.error("--soft-mix requires --render or --software")
    OUT = args.output.resolve()
    if args.soft_mix:
        OUT /= "soft-mix"
    OUT.mkdir(parents=True, exist_ok=True)
    for name in args.case or CASES:
        path = write_scene(name, CASES[name])
        print(path.name, flush=True)
        if args.render:
            for body in (["kerbin", "rss"] if args.body == "both" else [args.body]):
                if name == "tower-deck" and body != "kerbin":
                    continue
                for strength in ([0, .6, 1] if name == "closed" else [None]):
                    for controls in product(args.edge_strength or [None], args.cu_seed or [None],
                                            args.cu_lobes or [None], args.cu_density or [None]):
                        render(args.exe, path, body, strength, *controls, software=args.software,
                               soft_mix=args.soft_mix)
