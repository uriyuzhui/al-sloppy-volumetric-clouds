"""Verify continuous wind advection, zero epoch-boundary wipe/snap, and generate 1:1 visual filmstrips.

Usage:
    python tests/check_advection.py --dir .build/runs/advect_v1/replay --log .build/runs/advect_v1/temporal.log
"""
from __future__ import annotations

import argparse
import glob
import math
import os
import re
import sys
from pathlib import Path

import numpy as np
from panels import panel


def load_rgba(path: Path, w: int, h: int) -> np.ndarray:
    data = np.fromfile(path, dtype=np.uint8)
    assert data.size == w * h * 4, f"Unexpected size for {path}: {data.size} != {w*h*4}"
    return data.reshape(h, w, 4)[..., :3]


def gray(img: np.ndarray) -> np.ndarray:
    return (0.299 * img[..., 0] + 0.587 * img[..., 1] + 0.114 * img[..., 2]).astype(np.float32)


def ncc_shift(a: np.ndarray, b: np.ndarray, max_dx: int = 64, max_dy: int = 64,
              row_demean: bool = False, hann: bool = False) -> tuple[float, float, float, float]:
    """Return (dx, dy, peak_ncc, zero_shift_ncc) where b(y+dy, x+dx) matches a(y, x)."""
    if row_demean:
        a = a - a.mean(axis=1, keepdims=True)
        b = b - b.mean(axis=1, keepdims=True)
    else:
        a = a - a.mean()
        b = b - b.mean()
    if hann:
        win = np.hanning(a.shape[0])[:, None] * np.hanning(a.shape[1])[None, :]
        a = a * win
        b = b * win
    H, W = a.shape
    denom = float(np.linalg.norm(a) * np.linalg.norm(b))
    if denom < 1e-6:
        return 0.0, 0.0, 1.0, 1.0
    fa = np.fft.rfft2(a)
    fb = np.fft.rfft2(b)
    cc = np.fft.irfft2(fb * np.conj(fa), s=(H, W)) / denom
    ys = np.r_[0:min(max_dy + 1, H // 2), max(H // 2, H - max_dy):H]
    xs = np.r_[0:min(max_dx + 1, W // 2), max(W // 2, W - max_dx):W]
    sub = cc[np.ix_(ys, xs)]
    iy, ix = np.unravel_index(np.argmax(sub), sub.shape)
    py = int(ys[iy])
    px = int(xs[ix])
    dy = py - H if py > H // 2 else py
    dx = px - W if px > W // 2 else px
    c0 = float(cc[py, px])
    dx_sub, dy_sub = float(dx), float(dy)
    cxm, cxp = float(cc[py, (px - 1) % W]), float(cc[py, (px + 1) % W])
    cym, cyp = float(cc[(py - 1) % H, px]), float(cc[(py + 1) % H, px])
    dx_den = cxm - 2 * c0 + cxp
    dy_den = cym - 2 * c0 + cyp
    if abs(dx_den) > 1e-6:
        dx_sub += 0.5 * (cxm - cxp) / dx_den
    if abs(dy_den) > 1e-6:
        dy_sub += 0.5 * (cym - cyp) / dy_den
    return dx_sub, dy_sub, c0, float(cc[0, 0])


def save_strip(imgs, out_path, view, region):
    panel(out_path, f"Cloud motion   /   {view}",
          "1:1 frames in chronological order   |   Elapsed simulation time in seconds",
          [t for t, _ in imgs], [(region, [im for _, im in imgs])])


def overlap_ncc(a: np.ndarray, b: np.ndarray, dx: float, dy: float) -> float:
    """Score the integer correlation peak without wrapping the camera edges."""
    x, y = round(dx), round(dy)
    h, w = a.shape
    # The FFT can find the shift, but water entering the frame has no
    # counterpart on the opposite edge. Compare only the common footprint.
    u = a[max(0, -y):min(h, h-y), max(0, -x):min(w, w-x)]
    v = b[max(0, y):min(h, h+y), max(0, x):min(w, w+x)]
    if min(u.std(), v.std()) < .5:
        return 0.
    return float(np.corrcoef(u.ravel(), v.ravel())[0, 1])


def check_cumulus_drift(folder: Path, panels: Path, kind: str) -> int:
    """Check the crosswind fixtures on either side of the orbital blend."""
    # The synthetic column has -12 m/s east and +15 m/s north. The camera
    # looks down, north is up and the layer spans 100 m per display pixel.
    # Angular advection uses the source Earth radius even on Kerbin.
    pixels_per_sec = np.array([-12., -15.]) * (600000 / 6371000) / 100
    ticks = (0, 24, 48, 72, 96, 104)
    rows = []
    failed = False
    if kind == "streets":
        from check_sampling import aligned_streets, street_axis

        expected_axis = np.degrees(np.arctan2(-pixels_per_sec[1], pixels_per_sec[0]))
    # The closed sheet hides the ocean. Track the moving relief alone.
    shadow_visible = kind != "closed"
    columns = "cloudXY shadowXY" if shadow_visible else "cloudXY"
    print("km tick expectedXY", columns, "(display pixels)")
    for km in (40, 55, 70):
        frames = [load_rgba(folder / f"drift-{km}-{t:02d}.rgba", 640, 360) for t in ticks]
        if kind == "streets":
            # A translating field can have the right speed but the wrong
            # orientation. The fixed camera covers the same 36 km as --cu-climb.
            for tick, img in zip(ticks, frames):
                axis, strength = street_axis(img[..., 0] > 120)
                if not aligned_streets(axis, strength, expected_axis):
                    print(f"FAIL {km} km tick {tick} rows {axis:.1f}° concentration {strength:.2f}")
                    failed = True
        rows.append((f"{km} km", [img[76:280, 165:401] for img in frames]))
        # Isolate the sunlit cloud and its visible shadow on the test ocean.
        # Reject blank channels explicitly because ncc_shift treats two
        # constant images as a perfect match at zero displacement.
        cloud = [np.maximum(img[..., 0].astype(float) - 85, 0) for img in frames]
        channels = [("cloud", cloud)]
        if shadow_visible:
            channels.append(("shadow", [np.maximum(59 - img[..., 2].astype(float), 0)
                                        for img in frames]))
        for i, tick in enumerate(ticks[1:], 1):
            expected = pixels_per_sec * (6 * min(96, tick))
            offsets = []
            for name, masks in channels:
                dx, dy, _, _ = ncc_shift(masks[0], masks[i], 16, 16)
                score = overlap_ncc(masks[0], masks[i], dx, dy)
                offset = np.array([dx, dy])
                offsets.append(offset)
                # Allow parallax, partial shadow occlusion and UNORM wind rounding.
                if not (score >= .8 and np.linalg.norm(offset - expected) <= 1):
                    print(f"FAIL {km} km tick {tick} {name} shift {offset.round(2)} "
                          f"expected {expected.round(2)} correlation {score:.2f}")
                    failed = True
            print(km, tick, expected.round(2), *(v.round(2) for v in offsets))
    title = {"streets": "Cloud streets", "open": "Open cells", "cumulus": "Cumulus",
             "closed": "Closed deck relief"}[kind]
    if shadow_visible:
        title += " and ground shadows"
    panel(panels / f"{kind}-drift.png", title,
          "Kerbin   /   1:1 crops   /   Wind toward the upper left   /   Last column after eight frozen ticks",
          ["0 s", "144 s", "288 s", "432 s", "576 s", "Hold"], rows)
    return int(failed)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", type=Path, required=True)
    ap.add_argument("--log", type=Path, default=None)
    ap.add_argument("--panels", type=Path, default=None)
    drift = ap.add_mutually_exclusive_group()
    drift.add_argument("--cu-drift", dest="drift", action="store_const", const="cumulus",
                       help="check 640x360 Kerbin cu-crosswind frames")
    drift.add_argument("--open-drift", dest="drift", action="store_const", const="open",
                       help="check 640x360 Kerbin open-crosswind frames")
    drift.add_argument("--closed-drift", dest="drift", action="store_const", const="closed",
                       help="check relief motion in 640x360 Kerbin closed-crosswind frames")
    drift.add_argument("--streets-drift", dest="drift", action="store_const", const="streets",
                       help="check alignment and motion of 640x360 Kerbin streets-crosswind frames")
    args = ap.parse_args()

    out_dir = args.dir
    panels = args.panels or (out_dir.parent / "panel")
    panels.mkdir(parents=True, exist_ok=True)
    if args.drift:
        return check_cumulus_drift(out_dir, panels, args.drift)

    winds: dict[str, tuple[float, float, float, float]] = {}
    if args.log and args.log.is_file():
        raw_b = args.log.read_bytes()
        txt = raw_b.decode("utf-16", errors="replace") if raw_b.startswith((b"\xff\xfe", b"\xfe\xff")) else raw_b.decode("utf-8", errors="replace")
        for m in re.finditer(r"(ORBIT|FLIGHT)_WIND\s+(\S+)\s+uL=([-\d.]+)\s+vL=([-\d.]+)\s+uH=([-\d.]+)\s+vH=([-\d.]+)", txt):
            key = f"{m.group(1).lower()}_{m.group(2)}"
            winds[key] = tuple(float(m.group(i)) for i in range(3, 7))  # type: ignore

    failed = False

    # 1. Orbit 900s epoch-boundary continuity check
    bnd_files = sorted(out_dir.glob("adv_orb_bnd_*.rgba"))
    if len(bnd_files) >= 4:
        bnd_imgs = [(p.stem.split("_")[-1] + "s", load_rgba(p, 512, 512)) for p in bnd_files]
        maes, p99s, diff_vis = [], [], []
        for i in range(1, len(bnd_imgs)):
            d = np.abs(bnd_imgs[i][1].astype(np.float32) - bnd_imgs[i - 1][1].astype(np.float32)).mean(axis=2)
            maes.append(float(d.mean()))
            p99s.append(float(np.percentile(d, 99)))
            vis = np.clip(d[..., None] * 12.0, 0, 255).astype(np.uint8).repeat(3, axis=2)
            diff_vis.append(vis)
        med_p99 = float(np.median(p99s))
        max_p99 = float(np.max(p99s))
        ratio = max_p99 / max(med_p99, 1e-3)
        print(f"ORBIT 900s BOUNDARY ({len(bnd_files)} frames): med_p99={med_p99:.2f} max_p99={max_p99:.2f} ratio={ratio:.2f}x")
        for i in range(len(maes)):
            print(f"  {bnd_imgs[i][0]} -> {bnd_imgs[i+1][0]}: MAE={maes[i]:.3f} p99={p99s[i]:.2f}")
        rows = []
        for i in range(0, len(diff_vis), 2):
            # Each row starts where the previous pair ended.
            cells = diff_vis[i:i+2]
            if len(cells) == 1:
                cells.append(np.full_like(cells[0], (16, 27, 44)))
            rows.append(("\n".join(t for t, _ in bnd_imgs[i:i+3]), cells))
        panel(panels / "orbit_epoch_boundary_diffs.jpg", "Orbit   /   900 s atlas change",
              "Row times in seconds   |   Mean absolute RGB difference x12   |   Brighter pixels changed more",
              ["First to second time", "Second to third time"], rows)
        if ratio > 2.5 and max_p99 > 2.5:
            print("FAIL: Orbit epoch boundary snap/wipe detected!")
            failed = True
        else:
            print("PASS: Orbit 900s epoch boundary smooth (zero strip wipe/snap).")

    # 2. Orbit multi-hour directional translation check
    for vname in ("natl", "levant"):
        files = sorted(out_dir.glob(f"adv_orb_{vname}_*.rgba"))
        if len(files) >= 3:
            imgs = [(p.stem.split("_")[-1] + "s", load_rgba(p, 512, 512)) for p in files]
            save_strip(imgs, panels / f"orbit_advect_{vname}.jpg", "Orbit",
                       "North Atlantic" if vname == "natl" else "Levant")
            a = gray(imgs[0][1])[80:432, 80:432]
            b = gray(imgs[1][1])[80:432, 80:432]  # 0 -> 1800s (30 min)
            c = gray(imgs[2][1])[80:432, 80:432]  # 0 -> 3600s (1 hr)
            dx1, dy1, pk1, r01 = ncc_shift(a, b, max_dx=64, max_dy=64, hann=True)
            dx2, dy2, pk2, r02 = ncc_shift(a, c, max_dx=64, max_dy=64, hann=True)
            mag1 = math.hypot(dx1, dy1)
            mag2 = math.hypot(dx2, dy2)
            # In geoBasis(lon, lat): screen (+dx, -dy) = (East, North)
            print(f"ORBIT ADVECT {vname:6s}: 30m shift=({dx1:+.2f},{dy1:+.2f})px |{mag1:.2f}| ncc={pk1:.3f} (r0={r01:.3f}) | "
                  f"60m shift=({dx2:+.2f},{dy2:+.2f})px |{mag2:.2f}| ncc={pk2:.3f} (r0={r02:.3f})")
            wkey = f"orbit_{vname}"
            aligned = True
            min_px = 4.0
            if wkey in winds:
                uL, vL, uH, vH = winds[wkey]
                print(f"  wind ref: uL={uL:+.1f} vL={vL:+.1f} uH={uH:+.1f} vH={vH:+.1f} m/s")
                # Expected low-layer 60m shift at ~2000 km alt (3.75 km/px), accounting for flow/parcel blend
                low_spd = math.hypot(uL, vL)
                min_px = max(1.0, min(4.0, 0.40 * low_spd * 3600.0 / 3750.0))
                ex, ey = 0.5 * (uL + uH), -0.5 * (vL + vH)
                sx, sy = (dx2, dy2) if mag2 >= mag1 else (dx1, dy1)
                aligned = (sx * ex + sy * ey) > 0.0
                # For calm low-wind scenes dominated by a low cloud deck, accept alignment with low wind too
                if not aligned and low_spd > 0.5:
                    aligned = (sx * uL + sy * (-vL)) > 0.0
                if not aligned:
                    print(f"FAIL: Orbit {vname} shift ({sx:+.2f},{sy:+.2f}) opposed wind ref ({uL:+.1f},{vL:+.1f} / {uH:+.1f},{vH:+.1f})!")
            if max(mag1, mag2) < min_px:
                print(f"FAIL: Orbit {vname} clouds barely moved (max shift {max(mag1, mag2):.2f} px < {min_px:.2f} px)!")
                failed = True
            elif not aligned:
                failed = True
            else:
                print(f"PASS: Orbit {vname} clouds visibly translate with wind ({mag1:.1f} px @ 30m, {mag2:.1f} px @ 60m, gate {min_px:.1f} px).")

    # 3. Flight 50x directional advection check
    for vname in ("cape", "natl"):
        files = sorted(out_dir.glob(f"adv_fl_{vname}_*.rgba"))
        if len(files) >= 3:
            imgs = [(p.stem.split("_")[-1] + "s", load_rgba(p, 640, 360)) for p in files]
            save_strip(imgs, panels / f"flight_advect_{vname}.jpg", "Flight",
                       "North Atlantic" if vname == "natl" else "Cape Canaveral")
            # Row-demeaned NCC strips the static vertical sky-to-horizon gradient.
            a = gray(imgs[0][1])[16:190, 24:616]
            b = gray(imgs[1][1])[16:190, 24:616]  # 0 -> 75s
            c = gray(imgs[2][1])[16:190, 24:616]  # 0 -> 150s
            dx1, dy1, pk1, r01 = ncc_shift(a, b, max_dx=160, max_dy=24, row_demean=True)
            dx2, dy2, pk2, r02 = ncc_shift(a, c, max_dx=160, max_dy=24, row_demean=True)
            mag1 = math.hypot(dx1, dy1)
            mag2 = math.hypot(dx2, dy2)
            # Also report separate top-sky vs mid-deck bands to capture vertical wind shear
            t_dx1, t_dy1, t_pk1, _ = ncc_shift(gray(imgs[0][1])[16:95, 24:616], gray(imgs[1][1])[16:95, 24:616], max_dx=160, max_dy=24, row_demean=True)
            t_dx2, t_dy2, t_pk2, _ = ncc_shift(gray(imgs[0][1])[16:95, 24:616], gray(imgs[2][1])[16:95, 24:616], max_dx=160, max_dy=24, row_demean=True)
            m_dx1, m_dy1, m_pk1, _ = ncc_shift(gray(imgs[0][1])[95:190, 24:616], gray(imgs[1][1])[95:190, 24:616], max_dx=160, max_dy=24, row_demean=True)
            m_dx2, m_dy2, m_pk2, _ = ncc_shift(gray(imgs[0][1])[95:190, 24:616], gray(imgs[2][1])[95:190, 24:616], max_dx=160, max_dy=24, row_demean=True)
            print(f"FLIGHT ADVECT {vname:5s}: 75s=({dx1:+.1f},{dy1:+.1f})px ncc={pk1:.3f} (r0={r01:.3f}) | "
                  f"150s=({dx2:+.1f},{dy2:+.1f})px ncc={pk2:.3f} (r0={r02:.3f})")
            print(f"  top-sky [16:95] : 75s=({t_dx1:+.1f},{t_dy1:+.1f}) ncc={t_pk1:.3f} | 150s=({t_dx2:+.1f},{t_dy2:+.1f}) ncc={t_pk2:.3f}")
            print(f"  mid-deck[95:190]: 75s=({m_dx1:+.1f},{m_dy1:+.1f}) ncc={m_pk1:.3f} | 150s=({m_dx2:+.1f},{m_dy2:+.1f}) ncc={m_pk2:.3f}")
            wkey = f"flight_{vname}"
            if wkey in winds:
                uL, vL, uH, vH = winds[wkey]
                print(f"  wind ref: uL={uL:+.1f} vL={vL:+.1f} uH={uH:+.1f} vH={vH:+.1f} m/s")
            best_mag = max(mag1, mag2, math.hypot(t_dx1, t_dy1), math.hypot(t_dx2, t_dy2),
                           math.hypot(m_dx1, m_dy1), math.hypot(m_dx2, m_dy2))
            if best_mag < 6.0:
                print(f"FAIL: Flight {vname} clouds barely moved (best shift {best_mag:.2f} px)!")
                failed = True
            else:
                print(f"PASS: Flight {vname} clouds visibly translate (full {mag1:.1f}/{mag2:.1f} px, "
                      f"top {math.hypot(t_dx1,t_dy1):.1f}/{math.hypot(t_dx2,t_dy2):.1f} px, "
                      f"mid {math.hypot(m_dx1,m_dy1):.1f}/{math.hypot(m_dx2,m_dy2):.1f} px).")

    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
