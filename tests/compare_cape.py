"""Make a labeled, native-scale comparison from two --cape-motion capture directories."""
import argparse
from pathlib import Path

import numpy as np
from PIL import Image

from panels import panel


def read(folder, track, state):
    path = folder / f"{track}_{state}.rgba"
    return np.memmap(path, dtype=np.uint8, mode="r").reshape(1440, 2560, 4)[:, :, :3]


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
        scores = delta.reshape(8, 180, 8, 320, 3).mean((1, 3, 4))
        i, j = np.unravel_index(scores.argmax(), scores.shape)
        y, x = i * 180, j * 320
        rows.append((name, [a[y:y+180, x:x+320] for a in (old, read(before, key, "set"), new, ref)]))
    panel(dest, "Cape Canaveral   /   " + dest.stem.replace("_", " ").title(),
          "1440p   |   32 steps, divisor 2   |   1:1 crops at the largest remaining error in each row",
          ["Before  /  moving", "Before  /  settled", "Candidate  /  moving", "Candidate  /  settled"], rows)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after", "output"):
        ap.add_argument(name, type=Path)
    args = ap.parse_args()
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
    ])
    if (args.before / "spin_live.rgba").exists() and (args.after / "spin_live.rgba").exists():
        compare(args.before, args.after, args.output / "camera_orbit.png", [
            ("110 km arm\n2 deg/frame\nHistory active", "arc"),
            ("110 km arm\n6 deg/frame\nHistory reset", "spin"),
        ])
    if (args.after / "down_map.rgba").exists():
        coverage(args.before, args.after, args.output / "regional_coverage.png")
