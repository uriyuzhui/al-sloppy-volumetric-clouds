"""Pack a static ERA5 replay snapshot (`ASVR` v1) for the native D3D11 EarthProvider.

Reads the 37-level ERA5 profile extraction (`replay_vertical.py`), calibrated
8-regime semantic weights (`replay_semantics.py`), and circulation-based
cyclone detector (`replay_cyclone.py`) from the sibling `ksp-volumetric-clouds-fcn3-distill`
research checkout and writes a compact production-resolution binary snapshot:

  Header (16 bytes):
    magic[4]   = b"ASVR"
    version    = uint32(1)
    width      = uint32 (e.g. 720 or 360)
    height     = uint32 (e.g. 360 or 180)
  Storm table (16 + 8 * 32 = 272 bytes):
    stormCount = uint32 (0..8)
    reserved   = uint32[3]
    storms[8]  = float32[8] each:
      [0..2] unit sphere center (x, y, z) in geographic frame (0E=+X, N=+Y, 90E=+Z)
      [3]    peak wind speed (m/s)
      [4..6] local eastward/heading tangent unit vector (x, y, z)
      [7]    eye radius (km)
  Payload (4 * width * height * 4 bytes, RGBA8 north-first, lon -180..+180):
    Map 0 (layers):    R=low_cover, G=mid_cover, B=high_cover, A=sqrt(lwp)
    Map 1 (state):     R=sqrt(iwp), G=sqrt(cape/4000), B=u_low(+/-32m/s), A=v_low(+/-32m/s)
    Map 2 (semantics): R=closed_w,  G=open_w,    B=streets_w,  A=conv_mid_w
    Map 3 (vertical):  R=low_base/3km, G=low_top/4.5km, B=connectivity, A=cirrus_w
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DISTILL = REPO.parent / "ksp-volumetric-clouds-fcn3-distill"
for _sub in ("src", "scripts", "runs/replay_deps"):
    _p = str(DISTILL / _sub)
    if _p not in sys.path:
        sys.path.insert(0, _p)

import cv2
import numpy as np


def _add_distill_paths() -> None:
    pass


def _resize_map(arr: np.ndarray, w: int, h: int) -> np.ndarray:
    """Area-average downsample (or keep) a (360, 720) float32 map to (h, w)."""
    if arr.shape == (h, w):
        return arr.astype(np.float32)
    return cv2.resize(arr.astype(np.float32), (w, h), interpolation=cv2.INTER_AREA)


def _geo_xyz(lon_deg: float, lat_deg: float) -> np.ndarray:
    """Match asvc.hlsl geographic(): +X = (0E,0N), +Y = North Pole, +Z = (90E,0N)."""
    lon = np.deg2rad(lon_deg)
    lat = np.deg2rad(lat_deg)
    c = np.cos(lat)
    return np.array([c * np.cos(lon), np.sin(lat), c * np.sin(lon)], dtype=np.float32)


def _pack_u8(x: np.ndarray) -> np.ndarray:
    return np.rint(np.clip(x, 0.0, 1.0) * 255.0).astype(np.uint8)


def build_snapshot(hour: int, width: int, height: int, out_path: Path) -> dict:
    _add_distill_paths()
    import os
    prev_cwd = os.getcwd()
    os.chdir(DISTILL)
    try:
        from replay_vertical import vertical_column
        from replay_semantics import coarse_semantics
        from replay_cyclone import detect as detect_cyclones

        col = vertical_column(hour)
        sem = coarse_semantics(col)  # (8, 360, 720)
        storms_raw = detect_cyclones(hour)
    finally:
        os.chdir(prev_cwd)

    def R(a: np.ndarray) -> np.ndarray:
        return _resize_map(a, width, height)

    # Map 0: layers (low, mid, high, sqrt(lwp))
    m0 = np.stack([
        _pack_u8(R(col["cover"][0])),
        _pack_u8(R(col["cover"][1])),
        _pack_u8(R(col["cover"][2])),
        _pack_u8(np.sqrt(np.clip(R(col["liquid"]), 0.0, 1.0))),
    ], axis=-1)

    # Map 1: state (sqrt(iwp), sqrt(cape/4000), u_low +-32m/s, v_low +-32m/s)
    u_low = R(col["wind"][0, ..., 0])
    v_low = R(col["wind"][0, ..., 1])
    m1 = np.stack([
        _pack_u8(np.sqrt(np.clip(R(col["ice"]), 0.0, 1.0))),
        _pack_u8(np.sqrt(np.clip(R(col["cape"]) / 4000.0, 0.0, 1.0))),
        np.rint(np.clip(128.0 + u_low * 4.0, 0.0, 255.0)).astype(np.uint8),
        np.rint(np.clip(128.0 + v_low * 4.0, 0.0, 255.0)).astype(np.uint8),
    ], axis=-1)

    # Map 2: semantics (closed, open, streets, conv_mid) — cumulus = 1-R-G-B, frontal = 1-A
    closed_w = R(sem[0])
    open_w = R(sem[1])
    streets_w = R(sem[3])
    low_sum = closed_w + open_w + streets_w + R(sem[2])
    low_sum = np.maximum(low_sum, 1e-5)
    m2 = np.stack([
        _pack_u8(closed_w / low_sum),
        _pack_u8(open_w / low_sum),
        _pack_u8(streets_w / low_sum),
        _pack_u8(R(sem[5])),
    ], axis=-1)

    # Map 3: vertical geometry & high typing (low_base/3km, low_top/4.5km, connectivity, cirrus_w)
    conn = np.clip(0.55 * R(col["bridge_lm"]) + 0.45 * R(col["deep_column"]), 0.0, 1.0)
    m3 = np.stack([
        _pack_u8(R(col["base_km"][0]) / 3.0),
        _pack_u8(R(col["top_km"][0]) / 4.5),
        _pack_u8(conn),
        _pack_u8(R(sem[6])),
    ], axis=-1)

    # Storm table (up to 8 vortices in geographic unit-sphere coordinates)
    storm_records = []
    storm_meta = []
    for speed, cx, cy, peak, heading in storms_raw[:8]:
        lon_deg = cx * 0.5 - 180.0
        lat_deg = 90.0 - cy * 0.5
        center = _geo_xyz(lon_deg, lat_deg)
        # Local east & north unit vectors on sphere at (lon, lat)
        lon = np.deg2rad(lon_deg)
        lat = np.deg2rad(lat_deg)
        east = np.array([-np.sin(lon), 0.0, np.cos(lon)], dtype=np.float32)
        north = np.array([-np.cos(lon) * np.sin(lat), np.cos(lat), -np.sin(lon) * np.sin(lat)], dtype=np.float32)
        # Tangent vector oriented along shear heading
        axis = east * float(np.cos(heading)) + north * float(np.sin(heading))
        axis /= max(float(np.linalg.norm(axis)), 1e-6)
        eye_rad_km = float(np.clip(speed * 0.80, 12.0, 28.0))
        storm_records.append(struct.pack(
            "<8f",
            float(center[0]), float(center[1]), float(center[2]), float(peak),
            float(axis[0]), float(axis[1]), float(axis[2]), eye_rad_km,
        ))
        storm_meta.append(dict(
            lon_deg=round(lon_deg, 2), lat_deg=round(lat_deg, 2),
            tangential_speed=round(speed, 1), peak_wind=round(peak, 1),
            eye_radius_km=round(eye_rad_km, 1),
        ))
    while len(storm_records) < 8:
        storm_records.append(b"\x00" * 32)

    header = struct.pack("<4s3I", b"ASVR", 1, width, height)
    storm_hdr = struct.pack("<4I", len(storm_meta), 0, 0, 0) + b"".join(storm_records)
    payload = m0.tobytes() + m1.tobytes() + m2.tobytes() + m3.tobytes()
    blob = header + storm_hdr + payload

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    z_bytes = len(zlib.compress(blob, level=6))
    meta = dict(
        path=str(out_path),
        format="ASVR-v1",
        hour=hour,
        date="2017-09-08T00:00Z" if hour == 48 else f"hour-{hour}",
        width=width,
        height=height,
        raw_bytes=len(blob),
        zlib_bytes=z_bytes,
        sha256=hashlib.sha256(blob).hexdigest(),
        storms=storm_meta,
    )
    out_path.with_suffix(".json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    return meta


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--hour", type=int, default=48)
    ap.add_argument("--width", type=int, default=720)
    ap.add_argument("--height", type=int, default=360)
    ap.add_argument("--out", default=".build/replay/snapshot_720x360.bin")
    args = ap.parse_args()
    info = build_snapshot(args.hour, args.width, args.height, Path(args.out))
    print(json.dumps(info, indent=2))
