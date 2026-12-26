"""Compare two 1440p Cape motion or range captures at native scale."""
import argparse
import csv
from pathlib import Path

import numpy as np
from PIL import Image

from panels import panel


def read(folder, track, state):
    path = folder / f"{track}_{state}.rgba"
    return np.memmap(path, dtype=np.uint8, mode="r").reshape(1440, 2560, 4)[:, :, :3]


def timings(path, *, show_passes=False):
    """Ignore startup and keep exactly one steady window per Cape track."""
    frames, lag, wall = {}, {}, {}
    raw = path.read_bytes()
    # Windows PowerShell redirects native output to UTF-16 by default.
    encoding = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    lines = raw.decode(encoding).splitlines()
    if not any(line.startswith("rollover atlas_mean_ms=") for line in lines):
        raise ValueError(f"Missing annual replay rollover in {path}")
    for line in lines:
        fields = line.split()
        if fields[:1] == ["lag"]:
            _, name, _, p99 = fields
            if name in lag:
                raise ValueError(f"{path} repeats lag for {name}")
            lag[name] = int(p99)
        elif fields[:1] == ["wall"]:
            _, name, tick, qpc, submit, wait = fields
            key = name, int(tick)
            if 4 <= key[1] <= 19:
                if key in wall:
                    raise ValueError(f"{path} repeats wall time for {key}")
                wall[key] = float(qpc), float(submit), float(wait)
        elif len(fields) == 10 and fields[1].isdigit():
            name, tick = fields[0], int(fields[1])
            if 4 <= tick <= 19:
                track = frames.setdefault(name, {})
                if tick in track:
                    raise ValueError(f"{path} repeats {name} tick {tick}")
                track[tick] = tuple(map(float, fields[3:]))
    if not frames or frames.keys() != lag.keys() or any(len(t) != 16 for t in frames.values()):
        raise ValueError(f"Incomplete Cape motion log in {path}")
    keys = [(name, tick) for name, track in frames.items() for tick in track]
    if wall and set(keys) != wall.keys():
        raise ValueError(f"Incomplete Cape wall timing in {path}")
    if show_passes:
        gpu = np.array([frames[name][tick] for name, tick in keys])
        print(f"{path.name} | {len(keys)} frames | median / p95 / max ms and peak frame")
        columns = dict(zip(("total", "setup", "atlas", "light", "march", "history", "resolve"), gpu.T))
        if wall:
            _, columns["submit"], columns["wait"] = np.array([wall[k] for k in keys]).T
        for label, values in columns.items():
            name, tick = keys[values.argmax()]
            print(f"{label:8} {np.median(values):6.2f} {np.percentile(values, 95):6.2f} "
                  f"{values.max():6.2f}   {name} {tick}")
    result = {}
    for name, track in frames.items():
        total, march = np.array(list(track.values())).T[[0, 4]]
        result[name] = total.mean(), np.percentile(total, 95), march.mean(), lag[name]
    return result


def worst_tile(delta):
    scores = delta.reshape(8, 180, 8, 320, 3).mean((1, 3, 4))
    i, j = np.unravel_index(scores.argmax(), scores.shape)
    return np.s_[i*180:(i+1)*180, j*320:(j+1)*320]


def compare_detail(before, after, reference, output):
    """Compare the moving sparse grid and its recovery with fresh rays."""
    output.mkdir(parents=True, exist_ok=True)
    rows, previous = [], {}
    with (output / "detail.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["tick", "variant", "mae", "pixels_over_16", "peak", "temporal_mae", "tile_mae"])
        for tick in range(32):
            ref, a, b = [read(folder, "detail", f"{tick:02}") for folder in (reference, before, after)]
            for label, frame in (("control", a), ("candidate", b)):
                delta = np.subtract(frame, ref, dtype=np.int16)
                diff = np.abs(delta)
                change = np.abs(delta - previous[label]).mean() if tick else 0
                previous[label] = delta
                writer.writerow([tick, label, diff.mean(), (diff.max(axis=2)>16).sum(),
                                 diff.max(), change, diff[worst_tile(diff)].mean()])
            if tick in (4, 8, 16, 18, 31):
                tile = worst_tile(np.abs(np.subtract(b, a, dtype=np.int16)))
                rows.append((f"Frame {tick}", [v[tile].copy() for v in (ref, a, b)]))
    panel(output / "detail.png", "Cape   /   6 degree pivot, reversal and stop",
          "1440p   |   1:1 maximum change crops   |   reverse at 8, stop at 16   |   fixed weather",
          ["Full grid, no history", "Control", "Candidate"], rows)


def compare_range(before, after, output):
    """Find large local errors and changes in those errors during the same camera move."""
    output.mkdir(parents=True, exist_ok=True)
    previous = None
    scores = []
    with (output / "range.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["tick", "arm_km", "mae", "peak", "pixels_over_8", "tile_mae", "temporal_mae"])
        for tick in range(41):
            km = 25 + 10 * max(0, 16 - abs(tick - 16))
            track, state = f"range_{tick:02}", f"{km:03}km"
            a, b = read(before, track, state), read(after, track, state)
            delta = np.subtract(b, a, dtype=np.int16)
            diff = np.abs(delta)
            tile = worst_tile(diff)
            score = diff[tile].mean()
            # Subtract the control's own motion before measuring frame-to-frame error.
            change = np.abs(delta - previous) if previous is not None else np.zeros_like(delta)
            temporal = change.mean()
            previous = delta
            writer.writerow([tick, km, diff.mean(), diff.max(), (diff.max(axis=2) > 8).sum(), score, temporal])
            scores.append((score, temporal, tick, km, tile, worst_tile(change)))
    rows = []
    for label, frames in [("Out", scores[:17]), ("Back", scores[17:33]), ("Hold", scores[33:])]:
        _, _, tick, km, tile, _ = max(frames, key=lambda row: row[0])
        rows.append((label, tick, km, tile))
    _, _, tick, km, _, tile = max(scores[1:], key=lambda row: row[1])
    rows += [("Change", tick-1, scores[tick-1][3], tile), ("Change", tick, km, tile)]
    crops = []
    for label, tick, km, tile in rows:
        a, b = [read(folder, f"range_{tick:02}", f"{km:03}km")[tile].copy() for folder in (before, after)]
        diff = np.minimum(255, 4*np.abs(np.subtract(a, b, dtype=np.int16))).astype(np.uint8)
        crops.append((f"{label}  /  {tick}\n{km} km", [a, b, diff]))
    panel(output / "range.png", "Cape   /   Camera distance and reversal",
          "1440p   |   1:1 worst tiles per leg, then peak change pair   |   frame and camera arm length",
          ["Control", "Candidate", "Absolute RGB difference  /  4x"], crops)


def report(before, after, logs, output):
    old, new = (timings(path, show_passes=True) for path in logs)
    if old.keys() != new.keys():
        raise ValueError("Cape logs have different tracks")
    print("Ticks 4-19, before/after GPU ms and endpoint RGB errors (0-255)")
    print("Track          Mean          p95         March      Lag p99   Settled MAE")
    changes = []
    for name in sorted(new, key=lambda k: -new[k][1]):
        a, b = read(before, name, "set"), read(after, name, "set")
        drift = np.abs(a.astype(np.int16) - b)
        tile = worst_tile(drift)
        if drift[tile].any():
            diff = np.minimum(255, drift[tile]*8).astype(np.uint8)
            changes.append((drift[tile].mean(), name, [a[tile].copy(), b[tile].copy(), diff]))
        pairs = [f"{x:5.2f}/{y:5.2f}" for x, y in zip(old[name][:3], new[name][:3])]
        print(f"{name:10} {'  '.join(pairs)}    {old[name][3]:3}/{new[name][3]:3}     {drift.mean():6.3f}")
    if not changes:
        print("All settled RGB frames match exactly. No new difference grid generated.")
    else:
        rows = [(f"{name}\nMAE {score:.2f}", images)
                for score, name, images in sorted(changes, reverse=True)[:4]]
        panel(output / "settled_changes.png", "Cape Canaveral   /   Largest settled changes",
              "1:1 crops   |   1440p   |   Mean absolute RGB error per crop (0–255)   |   Differences clipped at 255",
              ["Before  /  settled", "Candidate  /  settled", "Absolute difference  /  8×"], rows)


def coverage(before, after, dest):
    frames = [read(after, "down", "map"), read(before, "down", "set"), read(after, "down", "set")]
    rows = [("Full view\n1:6 scale", [np.asarray(Image.fromarray(f).resize((427, 240),
            Image.Resampling.LANCZOS)) for f in frames])]
    for label, y, x in [("Centre", 600, 1067), ("Left edge", 550, 20), ("Lower right", 1070, 1900)]:
        rows.append((label + "\n1:1 crop", [f[y:y+240, x:x+427] for f in frames]))
    panel(dest, "Cape Canaveral   /   Regional coverage at 149.81 km",
          "Same near-vertical camera, time and wind   |   1440p, 32 steps   |   Local views settled for 32 frames",
          ["Orbital map  /  candidate, divisor 1", "Local  /  before, divisor 2",
           "Local  /  candidate, divisor 2"], rows)


def compare(before, after, dest, names):
    rows = []
    for name, key in names:
        old = read(before, key, "live")
        new = read(after, key, "live")
        ref = read(after, key, "set")
        # Pick the largest residual in the candidate.
        delta = np.abs(new.astype(np.float32) - ref)
        tile = worst_tile(delta)
        rows.append((name, [a[tile] for a in (old, read(before, key, "set"), new, ref)]))
    panel(dest, "Cape Canaveral   /   " + dest.stem.replace("_", " ").title(),
          "1440p   |   32 steps, divisor 2   |   1:1 crops at the largest remaining error in each row",
          ["Before  /  moving", "Before  /  settled", "Candidate  /  moving", "Candidate  /  settled"], rows)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after", "output"):
        ap.add_argument(name, type=Path)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--logs", nargs=2, type=Path, metavar=("BEFORE", "AFTER"),
                      help="also compare two complete --cape-motion logs")
    mode.add_argument("--cape-range", action="store_true", help="compare two --cape-range captures")
    mode.add_argument("--cape-detail", type=Path, metavar="REFERENCE",
                      help="compare --cape-detail captures to a --cape-detail-full directory")
    args = ap.parse_args()
    if args.cape_detail:
        compare_detail(args.before, args.after, args.cape_detail, args.output)
        raise SystemExit(0)
    if args.cape_range:
        compare_range(args.before, args.after, args.output)
        raise SystemExit(0)
    if args.logs:
        report(args.before, args.after, args.logs, args.output)
    compare(args.before, args.after, args.output / "above_deck.png", [
        ("Oblique\n101 m/frame\n82.7 km", "move101"),
        ("Oblique\n300 m/frame\n82.7 km", "move300"),
        ("Grazing\n150 m/frame\n82.7 km", "grazing"),
        ("Grazing\n450 m/frame\n82.7 km", "grazing450"),
        ("Grazing\n800 m/frame\n82.7 km", "grazing800"),
        ("Downward\n150 m/frame\n149.8 km", "down"),
    ])
    compare(args.before, args.after, args.output / "fast_motion.png", [
        ("Oblique\n450 m/frame\n82.7 km", "move450"),
        ("Oblique\n600 m/frame\n82.7 km", "move600"),
        ("Speed sweep\n0-410 m/frame\n82.7 km", "sweep"),
        ("Fast pan\n1.5 deg/frame\n82.7 km", "turn"),
        ("Low flight\n101 m/frame\n5.6 km", "low"),
    ])
    if (args.before / "spin_live.rgba").exists() and (args.after / "spin_live.rgba").exists():
        compare(args.before, args.after, args.output / "camera_orbit.png", [
            ("110 km arm\n2 deg/frame\nHistory active", "arc"),
            ("110 km arm\n6 deg/frame\nHistory reset", "spin"),
        ])
    if (args.after / "down_map.rgba").exists():
        coverage(args.before, args.after, args.output / "regional_coverage.png")
