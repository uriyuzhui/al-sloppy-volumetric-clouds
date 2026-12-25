"""Pack and inspect hybrid-resolution seekable ERA5 replay containers (`ASVR` v2).

Supports configurable per-map resolution so grid/channel trade-offs can be tuned later:
  Map 0 (layers):    RGBA8 [low_cover, mid_cover, high_cover, sqrt(lwp)]
  Map 1 (state):     RGBA8 [sqrt(iwp), sqrt(cape/4000), u_low(+-32m/s), v_low(+-32m/s)]
  Map 2 (semantics): RGBA8 [closed_w, open_w, streets_w, conv_mid_w]
  Map 3 (vertical):  RGBA8 [low_base/3km, low_top/4.5km, connectivity, cirrus_w]
  Map 4 (aux):       RGBA8 [u_high(+-50m/s), v_high(+-50m/s), surface_rh, sqrt(rain_rate)]
  Map 5 (thermo):    RGBA8 [t2m(210..330K), rh_upper, t_upper(190..270K), mslp_anom(+-50hPa)]

Usage:
  python tools/asvr_pack.py --mode 1962-week --out .build/replay/proto_1962_week.asvr
  python tools/asvr_pack.py --mode static-v2 --hour 48 --out .build/replay/static_v2.asvr
  python tools/asvr_pack.py --inspect .build/replay/proto_1962_week.asvr
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import struct
import sys
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DISTILL = REPO.parent / "ksp-volumetric-clouds-fcn3-distill"

np = None
cv2 = None


def _ensure_np():
    global np
    if np is None:
        if (REPO / ".build" / "deps").is_dir():
            sys.path.insert(0, str(REPO / ".build" / "deps"))
        import numpy as _np
        np = _np
    return np


def _ensure_cv2():
    global cv2
    if cv2 is None:
        for _sub in ("src", "scripts", "runs/replay_deps"):
            _p = str(DISTILL / _sub)
            if _p not in sys.path:
                sys.path.insert(0, _p)
        import cv2 as _cv2
        cv2 = _cv2
    return cv2

MAP_IDS = {
    "layers": 0,
    "state": 1,
    "sem": 2,
    "vert": 3,
    "aux": 4,
    "thermo": 5,
    "flow": 6,
}
MAP_ORDER = ("layers", "state", "sem", "vert", "aux", "thermo", "flow")
HDR_FMT = "<4s6II2d2Q"  # 64 bytes
DESC_FMT = "<I2H2I"     # 16 bytes
ENTRY_FMT = "<Q5I2I32f" # 288 bytes


def parse_res(s: str) -> tuple[int, int]:
    parts = s.lower().split("x")
    if len(parts) != 2:
        raise argparse.ArgumentTypeError(f"Expected WxH, got {s!r}")
    w, h = int(parts[0]), int(parts[1])
    if w < 8 or h < 4 or w > 4096 or h > 2048:
        raise argparse.ArgumentTypeError(f"Invalid resolution {w}x{h}")
    return w, h


def _resize(arr: np.ndarray, w: int, h: int) -> np.ndarray:
    a = arr.astype(np.float32)
    if a.shape == (h, w):
        return a
    return _ensure_cv2().resize(a, (w, h), interpolation=_ensure_cv2().INTER_AREA)


def _pack_u8(x: np.ndarray) -> np.ndarray:
    return np.rint(np.clip(x, 0.0, 1.0) * 255.0).astype(np.uint8)


def _sat(x: np.ndarray) -> np.ndarray:
    return np.clip(x, 0.0, 1.0).astype(np.float32)


def _geo_xyz(lon_deg: float, lat_deg: float) -> np.ndarray:
    lon = np.deg2rad(lon_deg)
    lat = np.deg2rad(lat_deg)
    c = np.cos(lat)
    return np.array([c * np.cos(lon), np.sin(lat), c * np.sin(lon)], dtype=np.float32)


def _pack_map(channels: list[np.ndarray], res: tuple[int, int]) -> bytes:
    w, h = res
    stacked = np.stack([_pack_u8(_resize(c, w, h)) for c in channels], axis=-1)
    return stacked.tobytes()


def _paeth_enc_plane(p: np.ndarray) -> np.ndarray:
    h, w = p.shape
    a = np.zeros((h, w), dtype=np.int16)
    a[:, 1:] = p[:, :-1]
    b = np.zeros((h, w), dtype=np.int16)
    b[1:, :] = p[:-1, :]
    c = np.zeros((h, w), dtype=np.int16)
    c[1:, 1:] = p[:-1, :-1]
    pr = a + b - c
    pa = np.abs(pr - a)
    pb = np.abs(pr - b)
    pc = np.abs(pr - c)
    pred = np.where((pa <= pb) & (pa <= pc), a, np.where(pb <= pc, b, c))
    return ((p.astype(np.int16) - pred) & 0xFF).astype(np.uint8)


def _encode_paeth_planar(raw_map: bytes, w: int, h: int) -> bytes:
    arr = np.frombuffer(raw_map, dtype=np.uint8).reshape((h, w, 4))
    return b"".join(_paeth_enc_plane(arr[..., c]).tobytes() for c in range(4))


QUANT_PRESETS = {
    "none": {},
    "light": {"layers": 0xFF, "state": 0xFE, "sem": 0xFC, "vert": 0xFC, "aux": 0xFC, "thermo": 0xFC},
    "med": {"layers": 0xFF, "state": 0xFC, "sem": 0xF8, "vert": 0xF8, "aux": 0xF8, "thermo": 0xF8},
}


# Phase 2 calibrated ridge coefficients (fit on 2017-01-19 + 2017-04-19, validated on 07-19/09-08/10-18).
# Note: dew-point depression is omitted from base0/top0 regression because cbh provides 72% of low_base
# and linear dd extrapolates poorly in arid regions (omitting dd improves val low_base r: 0.728 -> 0.883).
SL_PROXY_COEFS = {
    "base0": (0.615615, -0.202504, 0.439736, -0.204313, -0.433367, 0.157566, 0.0, -0.430214),
    "top0": (1.138676, -0.347826, 0.344547, 0.672923, -0.132671, 0.097465, 0.0, 0.140234, 0.059737, -0.041706),
    "top1": (3.364751, 1.016643, 1.143279, -0.679973, 2.400997, 1.422895, -0.067637, -0.055278, -0.098701, -0.636879),
    "bridge_lm": (-0.014751, 0.472188, 0.206799, -0.01454, -0.139914, -0.058938, 0.133101, -0.014804, 0.008296, 0.011305),
    "deep_col": (0.008235, 0.717873, -0.181744, -0.024064, -0.110475, 0.113673, -0.03503, 0.085004, -0.021985, -0.020957),
}


def build_sl_wb2_maps(
    cov_full: np.ndarray,
    *,
    blh_m: np.ndarray,
    cbh_m: np.ndarray,
    liquid: np.ndarray,
    ice: np.ndarray,
    cape: np.ndarray,
    rain: np.ndarray,
    conv: np.ndarray,
    t2m_k: np.ndarray,
    dew_k: np.ndarray,
    mslp_pa: np.ndarray,
    u850: np.ndarray,
    v850: np.ndarray,
    u250: np.ndarray,
    v250: np.ndarray,
    land: np.ndarray,
    lat_deg_1d: np.ndarray,
    layers_res: tuple[int, int] = (360, 180),
) -> dict[str, list[np.ndarray]]:
    """Build Hybrid ASVR v2 maps from single-level ARCO + WB2 winds (no 37-level cube needed).

    All 2D input arrays except `cov_full` (`(3, Hc, Wc)`, -180..+180 lon, north-first)
    are expected on the same grid (e.g. `(360, 720)`). Uses the exact `replay_semantics.coarse_semantics`
    physical affinities fed by Phase 2 calibrated vertical proxies.
    """
    _ensure_np()
    _ensure_cv2()
    from replay_semantics import coarse_semantics

    h, w = blh_m.shape
    low = _resize(cov_full[0], w, h)
    mid = _resize(cov_full[1], w, h)
    high = _resize(cov_full[2], w, h)
    blh_km = np.clip(blh_m.astype(np.float32) / 1000.0, 0.05, 5.0)
    liq = np.clip(liquid.astype(np.float32), 0.0, 2.0)
    ic = np.clip(ice.astype(np.float32), 0.0, 2.0)
    cp = np.clip(cape.astype(np.float32), 0.0, 6000.0)
    rn = np.clip(rain.astype(np.float32), 0.0, 0.05)
    cv = np.clip(conv.astype(np.float32), 0.0, 0.05)
    liq_s = np.sqrt(np.clip(liq, 0.0, 1.0))
    ice_s = np.sqrt(np.clip(ic, 0.0, 1.0))
    cp_s = np.sqrt(np.clip(cp / 4000.0, 0.0, 1.0))
    rn_s = np.sqrt(np.clip(rn / 1e-4, 0.0, 4.0))
    cv_s = np.sqrt(np.clip(cv / 1e-4, 0.0, 4.0))
    lat_abs = np.broadcast_to(np.abs(lat_deg_1d[:, None]) / 90.0, (h, w)).astype(np.float32)
    ones = np.ones((h, w), dtype=np.float32)
    dd_c = np.full((h, w), 0.35, dtype=np.float32)

    def _lin(key: str, feats: list[np.ndarray]) -> np.ndarray:
        coef = SL_PROXY_COEFS[key]
        out = np.zeros((h, w), dtype=np.float32)
        for c, f in zip(coef, feats):
            if c != 0.0:
                out += np.float32(c) * f
        return out

    base0 = _lin("base0", [ones, low, blh_km, liq_s, cp_s, land, dd_c, lat_abs])
    cbh_km = np.where(np.isfinite(cbh_m) & (cbh_m > 5.0) & (cbh_m < 18000.0), cbh_m / 1000.0, np.nan).astype(np.float32)
    low_cbh = np.isfinite(cbh_km) & (cbh_km < 2.8) & (low > 0.04)
    base0 = np.clip(np.where(low_cbh, 0.72 * cbh_km + 0.28 * np.clip(base0, 0.05, 2.6), base0), 0.05, 2.6).astype(np.float32)
    top0 = np.clip(np.maximum(_lin("top0", [ones, low, blh_km, liq_s, cp_s, land, dd_c, rn_s, cv_s, lat_abs]), base0 + 0.22), 0.30, 3.6).astype(np.float32)
    thick0 = np.maximum(0.0, top0 - base0).astype(np.float32)
    top1 = np.clip(_lin("top1", [ones, mid, high, liq_s, ice_s, cp_s, rn_s, cv_s, lat_abs, low * mid]), 2.2, 8.0).astype(np.float32)
    base1 = np.clip(np.minimum(top1 - 0.5, 3.2), 1.6, 6.2).astype(np.float32)
    bridge_lm = _sat(_lin("bridge_lm", [ones, low * mid, np.minimum(low, mid), liq_s, ice_s, cp_s, rn_s, cv_s, blh_km, lat_abs]))
    deep_col = _sat(_lin("deep_col", [ones, low * mid * high, np.minimum(np.minimum(low, mid), high), mid * high, liq_s, ice_s, cp_s, rn_s, cv_s, lat_abs]))

    dew_dep = np.clip(t2m_k - dew_k, 0.0, 30.0).astype(np.float32)
    humidity = np.clip(1.0 - dew_dep / 8.0, 0.0, 1.0).astype(np.float32)
    capped_proxy = ((0.55 * _sat((1.35 - blh_km) / 0.85) + 0.45 * _sat((1.55 - thick0) / 0.90))
                    * (0.55 + 0.45 * humidity) * _sat(1.0 - cp / 450.0)).astype(np.float32)
    deep_mbl = (_sat((blh_km - 0.55) / 0.90) * _sat((thick0 - 0.35) / 0.85) * (1.0 - 0.85 * land)).astype(np.float32)
    cos_lat = np.maximum(0.2, np.cos(np.deg2rad(lat_deg_1d[:, None]))).astype(np.float32)
    ddx = (np.roll(dew_k, -1, axis=1) - np.roll(dew_k, 1, axis=1)) * 0.5 / cos_lat
    ddy = -np.gradient(dew_k, axis=0)
    front_grad = np.hypot(ddx, ddy).astype(np.float32)

    w_low = np.stack([u850, v850], axis=-1).astype(np.float32)
    w_high = np.stack([u250, v250], axis=-1).astype(np.float32)
    col = dict(
        cover=np.stack([low, mid, high], axis=0),
        base_km=np.stack([base0, base1, np.full_like(low, 8.2)], axis=0),
        top_km=np.stack([top0, top1, np.full_like(low, 10.6)], axis=0),
        thick_km=np.stack([thick0, np.maximum(0.35, top1 - base1), np.full_like(low, 2.4)], axis=0),
        bridge_lm=bridge_lm, bridge_mh=np.zeros_like(low), deep_column=deep_col,
        t2m_k=t2m_k.astype(np.float32), dew_dep=dew_dep, humidity=humidity, blh_km=blh_km,
        capped_proxy=capped_proxy, deep_mbl=deep_mbl, front_grad=front_grad,
        rain=rn, conv=cv, cape=cp, liquid=liq, ice=ic,
        low_speed=np.linalg.norm(w_low, axis=-1).astype(np.float32),
        high_speed=np.linalg.norm(w_high, axis=-1).astype(np.float32),
        shear_lh_mag=np.linalg.norm(w_high - w_low, axis=-1).astype(np.float32),
        land=land.astype(np.float32),
    )
    sem = coarse_semantics(col)
    closed_w, open_w, streets_w = sem[0], sem[1], sem[3]
    lsum = np.maximum(closed_w + open_w + streets_w + sem[2], 1e-5)
    conn = np.clip(0.55 * bridge_lm + 0.45 * deep_col, 0.0, 1.0)
    lw, lh = layers_res
    return {
        "layers": [_resize(cov_full[0], lw, lh), _resize(cov_full[1], lw, lh),
                   _resize(cov_full[2], lw, lh), np.sqrt(np.clip(_resize(liq, lw, lh), 0.0, 1.0))],
        "state": [ice_s, cp_s, (u850 + 32.0) / 64.0, (v850 + 32.0) / 64.0],
        "sem": [closed_w / lsum, open_w / lsum, streets_w / lsum, sem[5]],
        "vert": [base0 / 3.0, top0 / 4.5, conn, sem[6]],
        "aux": [(u250 + 50.0) / 100.0, (v250 + 50.0) / 100.0, humidity,
                np.sqrt(np.clip(rn / 2.5e-5, 0.0, 1.0))],
        "thermo": [(t2m_k - 210.0) / 120.0, _sat(0.2 + 0.7 * high),
                   np.clip((t2m_k - 62.0 + 8.0 * np.sin(np.deg2rad(lat_deg_1d[:, None])) ** 2 - 190.0) / 80.0, 0.0, 1.0),
                   (mslp_pa / 100.0 - 1013.0 + 50.0) / 100.0],
    }


def _pack_storm_records(storms: list[tuple[np.ndarray, float, np.ndarray, float]]) -> tuple[int, bytes]:
    recs = []
    for center, peak, axis, eye_km in storms[:8]:
        recs.append(struct.pack(
            "<8f",
            float(center[0]), float(center[1]), float(center[2]), float(peak),
            float(axis[0]), float(axis[1]), float(axis[2]), float(eye_km),
        ))
    while len(recs) < 8:
        recs.append(b"\x00" * 32)
    return min(len(storms), 8), b"".join(recs)


def _detect_cyclones_coarse(u10: np.ndarray, v10: np.ndarray, msl_anom: np.ndarray,
                            lat: np.ndarray, lon: np.ndarray) -> list[tuple[np.ndarray, float, np.ndarray, float]]:
    """Lightweight vorticity + pressure-depression tracker for 1962 coarse wind/MSLP fields."""
    # Find deepest low-pressure tropical/subtropical depressions (|lat| < 42 deg)
    score = -msl_anom.copy()
    lat_mask = (np.abs(lat) < 42.0)[:, None]
    speed = np.hypot(u10, v10)
    score = np.where(lat_mask & (speed > 10.0), score * (0.6 + 0.04 * speed), -1e9)
    found: list[tuple[float, float, float, float]] = []
    h, w = score.shape
    for _ in range(4):
        idx = int(np.argmax(score))
        val = float(score.flat[idx])
        if val < 450.0:  # weak depression gate (Pa * factor)
            break
        iy, ix = divmod(idx, w)
        lon_d = float(lon[ix])
        lat_d = float(lat[iy])
        peak = float(np.clip(speed[iy, ix] * 1.6, 18.0, 58.0))
        eye_km = float(np.clip(14.0 + (peak - 18.0) * 0.25, 12.0, 26.0))
        found.append((lon_d, lat_d, peak, eye_km))
        # Suppress within 18 deg
        for dy in range(-5, 6):
            yy = iy + dy
            if 0 <= yy < h:
                for dx in range(-5, 6):
                    xx = (ix + dx) % w
                    score[yy, xx] = -1e9
    out = []
    for lon_d, lat_d, peak, eye_km in found:
        center = _geo_xyz(lon_d, lat_d)
        lr = np.deg2rad(lon_d)
        east = np.array([-np.sin(lr), 0.0, np.cos(lr)], dtype=np.float32)
        out.append((center, peak, east, eye_km))
    return out


def _track_storms(per_frame: list[list[tuple[np.ndarray, float, np.ndarray, float]]]) -> list[list[tuple[np.ndarray, float, np.ndarray, float]]]:
    """Keep consistent storm slot indices across consecutive frames so interpolation never jumps."""
    slots: list[tuple[np.ndarray, float, np.ndarray, float] | None] = [None] * 8
    tracked: list[list[tuple[np.ndarray, float, np.ndarray, float]]] = []
    for frame in per_frame:
        new_slots: list[tuple[np.ndarray, float, np.ndarray, float] | None] = [None] * 8
        used = [False] * len(frame)
        # Match existing active slots to nearest storm within ~12 deg
        for si, prev in enumerate(slots):
            if prev is None:
                continue
            best_j, best_dot = -1, 0.978  # cos(12 deg)
            for j, cand in enumerate(frame):
                if used[j]:
                    continue
                d = float(np.dot(prev[0], cand[0]))
                if d > best_dot:
                    best_dot = d
                    best_j = j
            if best_j >= 0:
                new_slots[si] = frame[best_j]
                used[best_j] = True
        # Assign unmatched storms to empty slots
        for j, cand in enumerate(frame):
            if used[j]:
                continue
            for si in range(8):
                if new_slots[si] is None:
                    new_slots[si] = cand
                    break
        slots = new_slots
        # Pack compacted up to highest occupied index
        last = -1
        for si in range(8):
            if slots[si] is not None:
                last = si
        out_f = []
        for si in range(last + 1):
            if slots[si] is not None:
                out_f.append(slots[si])
            else:
                out_f.append((np.array([1.0, 0.0, 0.0], dtype=np.float32), 0.0,
                              np.array([0.0, 0.0, 1.0], dtype=np.float32), 12.0))
        tracked.append(out_f)
    return tracked


def write_asvr_v2(out_path: Path, map_res: dict[str, tuple[int, int]],
                  frames_maps: list[dict[str, list[np.ndarray]]],
                  frames_storms: list[list[tuple[np.ndarray, float, np.ndarray, float]]],
                  dt_seconds: int, periodic: bool, codec: str,
                  epoch_start_ut: float = 0.0, quant: str = "none") -> dict:
    assert len(frames_maps) == len(frames_storms)
    codec_map = {"raw": 0, "zlib": 1, "zlib-paeth": 2}
    if codec not in codec_map:
        raise ValueError(f"Unknown codec {codec!r}")
    codec_id = codec_map[codec]
    qmasks = QUANT_PRESETS[quant]
    flags = 1 if periodic else 0
    map_descs = []
    frame_raw_bytes = 0
    for name in MAP_ORDER:
        if name not in map_res:
            continue
        w, h = map_res[name]
        map_descs.append((MAP_IDS[name], w, h, 0, 0))
        frame_raw_bytes += w * h * 4

    header_size = struct.calcsize(HDR_FMT) + len(map_descs) * struct.calcsize(DESC_FMT)
    cur_offset = header_size
    entries = []
    blobs = []
    map_comp_totals = {name: 0 for name in map_res}
    map_raw_totals = {name: 0 for name in map_res}

    for fm, fs in zip(frames_maps, frames_storms):
        raw_parts = []
        enc_parts = []
        for name in MAP_ORDER:
            if name not in map_res:
                continue
            w, h = map_res[name]
            raw_m = _pack_map(fm[name], (w, h))
            mask = qmasks.get(name, 0xFF)
            if mask != 0xFF:
                raw_m = (np.frombuffer(raw_m, dtype=np.uint8) & mask).tobytes()
            raw_parts.append(raw_m)
            map_raw_totals[name] += len(raw_m)
            if codec_id == 2:
                em = _encode_paeth_planar(raw_m, w, h)
                enc_parts.append(em)
                map_comp_totals[name] += len(zlib.compress(em, 6))
            elif codec_id == 1:
                map_comp_totals[name] += len(zlib.compress(raw_m, 6))
        raw = b"".join(raw_parts)
        assert len(raw) == frame_raw_bytes
        if codec_id == 2:
            comp = zlib.compress(b"".join(enc_parts), level=6)
        elif codec_id == 1:
            comp = zlib.compress(raw, level=6)
        else:
            comp = raw
        sc, sbytes = _pack_storm_records(fs)
        entries.append((cur_offset, len(comp), len(raw), sc, 0, 0, 0, sbytes))
        blobs.append(comp)
        cur_offset += len(comp)

    index_offset = cur_offset
    period_s = float(dt_seconds * len(frames_maps)) if periodic else float(dt_seconds * max(1, len(frames_maps) - 1))
    hdr_bytes = struct.pack(
        HDR_FMT,
        b"ASVR", 2, flags, codec_id,
        len(frames_maps), dt_seconds, len(map_descs), 0,
        float(epoch_start_ut), period_s, index_offset, 0,
    )
    desc_bytes = b"".join(struct.pack(DESC_FMT, *d) for d in map_descs)
    idx_bytes = b"".join(
        struct.pack("<Q6I", e[0], e[1], e[2], e[3], e[4], e[5], e[6]) + e[7]
        for e in entries
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(hdr_bytes)
        f.write(desc_bytes)
        for blob in blobs:
            f.write(blob)
        f.write(idx_bytes)

    total_bytes = out_path.stat().st_size
    n_f = len(frames_maps)
    return {
        "path": str(out_path),
        "format": "ASVR-v2",
        "codec": codec,
        "frames": n_f,
        "dt_seconds": dt_seconds,
        "periodic": periodic,
        "maps": {k: f"{v[0]}x{v[1]}" for k, v in map_res.items()},
        "frame_raw_bytes": frame_raw_bytes,
        "avg_frame_comp_bytes": round(sum(len(b) for b in blobs) / max(1, n_f)),
        "total_bytes": total_bytes,
        "projected_1yr_6h_mib": round((sum(len(b) for b in blobs) / max(1, n_f)) * 1460 / 1048576, 1),
        "per_map_avg_raw_bytes": {k: round(v / max(1, n_f)) for k, v in map_raw_totals.items()},
        "per_map_avg_zlib6_bytes": {k: round(v / max(1, n_f)) for k, v in map_comp_totals.items()} if codec_id >= 1 else None,
        "sha256": hashlib.sha256(out_path.read_bytes()).hexdigest(),
    }


def _resize_wrap(arr: np.ndarray, w: int, h: int, area: bool = False) -> np.ndarray:
    a = arr.astype(np.float32)
    if a.shape == (h, w):
        return a
    _cv2 = _ensure_cv2()
    ah, aw = a.shape[:2]
    pad = max(1, min(4, aw // 8))
    ext = np.concatenate([a[:, -pad:], a, a[:, :pad]], axis=1)
    interp = _cv2.INTER_AREA if (area or (w < aw and h < ah)) else _cv2.INTER_LINEAR
    ext_w = int(round(w * (aw + 2 * pad) / aw))
    up = _cv2.resize(ext, (ext_w, h), interpolation=interp)
    sx = int(round(w * pad / aw))
    return up[:, sx : sx + w].astype(np.float32)


def _dis_flow_cycle_px(a: np.ndarray, b: np.ndarray, wx: np.ndarray, wy: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Bidirectional periodic DIS optical flow (pixels on a.shape) with cycle-consistency wind fallback."""
    _cv2 = _ensure_cv2()
    h, w = a.shape
    au8 = np.rint(np.clip(a, 0.0, 1.0) * 255.0).astype(np.uint8)
    bu8 = np.rint(np.clip(b, 0.0, 1.0) * 255.0).astype(np.uint8)
    pad = w // 8
    ap = np.pad(au8, ((0, 0), (pad, pad)), mode="wrap")
    bp = np.pad(bu8, ((0, 0), (pad, pad)), mode="wrap")
    dis = _cv2.DISOpticalFlow_create(_cv2.DISOPTICAL_FLOW_PRESET_FAST)
    f01 = dis.calc(ap, bp, None)[:, pad:-pad].astype(np.float32)
    f10 = dis.calc(bp, ap, None)[:, pad:-pad].astype(np.float32)
    gx, gy = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    rx = np.mod(gx + f01[..., 0], float(w)).astype(np.float32)
    ry = np.clip(gy + f01[..., 1], 0.0, h - 1.0).astype(np.float32)
    rev = _cv2.remap(f10, rx, ry, _cv2.INTER_LINEAR, borderMode=_cv2.BORDER_WRAP)
    cyc = np.hypot(f01[..., 0] + rev[..., 0], f01[..., 1] + rev[..., 1])
    trust = np.clip(1.0 - (cyc - 0.6) / 2.2, 0.0, 1.0).astype(np.float32)
    fx = np.clip(f01[..., 0], -8.0, 8.0) * trust + wx * (1.0 - trust)
    fy = np.clip(f01[..., 1], -8.0, 8.0) * trust + wy * (1.0 - trust)
    return np.clip(fx, -8.0, 8.0), np.clip(fy, -8.0, 8.0)


def compute_flow_map(
    low0: np.ndarray, high0: np.ndarray,
    low1: np.ndarray, high1: np.ndarray,
    u_low: np.ndarray, v_low: np.ndarray,
    u_high: np.ndarray, v_high: np.ndarray,
    flow_res: tuple[int, int] = (180, 90),
    dt_seconds: float = 21600.0,
) -> list[np.ndarray]:
    """Compute [dxL, dyL, dxH, dyH] normalized [0..1] (+-8 px on 360x180) at flow_res."""
    fw, fh = flow_res
    w, h = 360, 180
    l0 = _resize(low0, w, h)
    l1 = _resize(low1, w, h)
    h0 = _resize(high0, w, h)
    h1 = _resize(high1, w, h)
    lat_1d = (89.5 - np.arange(h, dtype=np.float32))
    cos_lat = np.maximum(0.12, np.cos(np.deg2rad(lat_1d)))[:, None]
    cell_x = 111195.0 * cos_lat
    cell_y = 111195.0
    ul = _resize_wrap(u_low, w, h)
    vl = _resize_wrap(v_low, w, h)
    uh = _resize_wrap(u_high, w, h)
    vh = _resize_wrap(v_high, w, h)
    wxl = np.clip(ul * dt_seconds / cell_x, -8.0, 8.0)
    wyl = np.clip(-vl * dt_seconds / cell_y, -8.0, 8.0)
    wxh = np.clip(uh * dt_seconds / cell_x, -8.0, 8.0)
    wyh = np.clip(-vh * dt_seconds / cell_y, -8.0, 8.0)
    dxL, dyL = _dis_flow_cycle_px(l0, l1, wxl, wyl)
    dxH, dyH = _dis_flow_cycle_px(h0, h1, wxh, wyh)
    return [
        np.clip((_resize_wrap(dxL, fw, fh, area=True) / 8.0) * 0.5 + 0.5, 0.0, 1.0),
        np.clip((_resize_wrap(dyL, fw, fh, area=True) / 8.0) * 0.5 + 0.5, 0.0, 1.0),
        np.clip((_resize_wrap(dxH, fw, fh, area=True) / 8.0) * 0.5 + 0.5, 0.0, 1.0),
        np.clip((_resize_wrap(dyH, fw, fh, area=True) / 8.0) * 0.5 + 0.5, 0.0, 1.0),
    ]


def build_1962_week(args: argparse.Namespace) -> dict:
    _ensure_np()
    full_dir = DISTILL / "runs" / "loop_1962_1963_365" / "full025"
    pts_dir = DISTILL / "data" / "points"
    start = dt.datetime(1962, 7, 16, 0, 0)
    n_frames = args.frames
    # Load static land mask (0=ocean, 1=land) if available
    land_src = DISTILL / "data" / "static.npz"
    if land_src.exists():
        st = np.load(land_src)["static"].astype(np.float32)
        land_48 = np.clip((np.roll(st[0], st.shape[2] // 2, axis=1) - 0.35) / 0.30, 0.0, 1.0)
        assert land_48[18, 52] > 0.7 and land_48[24, 10] < 0.15, "land_48 longitude alignment check failed"
    else:
        land_48 = np.zeros((48, 96), dtype=np.float32)

    frames_maps = []
    raw_storms = []
    aligned_checked = False

    for i in range(n_frames):
        ts = start + dt.timedelta(hours=6 * i)
        stem = ts.strftime("%Y-%m-%dT%H")
        f_cov = full_dir / f"{stem}.npy"
        f_npz = pts_dir / f"{stem}.npz"
        if not f_cov.exists() or not f_npz.exists():
            raise FileNotFoundError(f"Missing 1962 data for {stem}: {f_cov.exists()=}, {f_npz.exists()=}")

        cov = np.load(f_cov).astype(np.float32) / 255.0  # (4, 721, 1440): low, mid, high, total
        # Drop duplicate South Pole row (721 -> 720) and roll 0..360 -> -180..+180 lon
        cov = np.roll(cov[:, :720, :], 720, axis=2)
        npz = np.load(f_npz)
        fld = npz["fields"].astype(np.float32)  # (13, 48, 96)
        lat = npz["latitude"].astype(np.float32)
        lon = npz["longitude"].astype(np.float32)

        # Verify/assert longitude alignment between rolled full025 and npz once on frame 0
        if not aligned_checked:
            _cv2 = _ensure_cv2()
            c0_48 = _cv2.resize(cov[0], (96, 48), interpolation=_cv2.INTER_AREA)
            corr_direct = float(np.corrcoef(c0_48.ravel(), fld[0].ravel())[0, 1])
            corr_roll = float(np.corrcoef(np.roll(c0_48, 48, axis=1).ravel(), fld[0].ravel())[0, 1])
            print(f"Alignment check {stem}: corr_aligned={corr_direct:.4f}, corr_roll180={corr_roll:.4f}", flush=True)
            if corr_direct < 0.95 or corr_direct <= corr_roll + 0.1:
                raise RuntimeError(f"Unexpected alignment between rolled full025 and npz: {corr_direct:.4f}")
            aligned_checked = True

        # Field order: [0:low, 1:mid, 2:high, 3:tcwv, 4:msl_anom, 5:u10, 6:v10, 7:u500, 8:v500, 9:liq, 10:ice, 11:cape, 12:total]
        low_48, mid_48, high_48 = fld[0], fld[1], fld[2]
        tcwv, msl_anom = fld[3], fld[4]
        u10, v10, u500, v500 = fld[5], fld[6], fld[7], fld[8]
        liq, ice, cape = np.maximum(0.0, fld[9]), np.maximum(0.0, fld[10]), np.maximum(0.0, fld[11])
        spd_low = np.hypot(u10, v10)
        spd_high = np.hypot(u500, v500)
        ocean = 1.0 - land_48

        # Physically grounded proxy semantics on (48, 96) combined with 0.25 deg cover
        lw, lh = args.layers_res
        low_hi = _resize(cov[0], lw, lh)
        mid_hi = _resize(cov[1], lw, lh)
        high_hi = _resize(cov[2], lw, lh)
        lwp_hi = _resize(liq, lw, lh)
        # Enhance lwp mildly with high-res cover so sharp fronts retain optical contrast
        lwp_hi = np.maximum(lwp_hi, 0.0) * (0.45 + 0.55 * np.maximum(low_hi, mid_hi))

        lat_grid = np.broadcast_to(lat[:, None], (48, 96)).astype(np.float32)
        abs_lat = np.abs(lat_grid)
        quiet_upper = _sat(1.0 - (mid_48 + high_48) / 0.55)
        closed_aff = _sat((low_48 - 0.42) / 0.36) * _sat(0.45 + 0.55 * quiet_upper) * _sat(1.0 - cape / 420.0) * (0.45 + 0.55 * ocean)
        open_aff = ocean * _sat((low_48 - 0.16) / 0.28) * (1.0 - _sat((low_48 - 0.85) / 0.15)) * _sat(1.0 - cape / 650.0) * _sat(0.35 + 0.65 * (1.0 - abs_lat / 65.0))
        streets_aff = _sat((spd_low - 6.5) / 7.0) * _sat((low_48 - 0.15) / 0.35) * _sat(1.0 - cape / 500.0)
        cu_aff = np.maximum(0.08, _sat(1.0 - low_48 * 0.7) * (0.4 + 0.6 * _sat(cape / 400.0)))
        ssum = np.maximum(closed_aff + open_aff + streets_aff + cu_aff, 1e-5)
        closed_w = closed_aff / ssum
        open_w = open_aff / ssum
        streets_w = streets_aff / ssum
        conv_mid = _sat(0.55 * (cape / 900.0) + 0.45 * (liq + ice) * 1.4 - 0.15 * np.abs(abs_lat - 10.0) / 50.0)

        # Vertical & aux proxies
        low_base = _sat(0.22 + 0.16 * (1.0 - low_48) + 0.08 * land_48 - 0.08 * _sat(tcwv / 55.0))
        low_top = _sat(low_base + 0.18 + 0.22 * _sat(cape / 1200.0) + 0.10 * open_w)
        conn = _sat(0.50 * (low_48 * mid_48) + 0.50 * _sat(cape / 1000.0))
        cirrus_w = _sat(0.35 + 0.45 * _sat((spd_high - 10.0) / 22.0) - 0.25 * _sat(ice * 2.5))

        # Aux: u_high/v_high (+-50 m/s), surface RH proxy from tcwv & latitude, rain proxy from liq+cape
        t2m_k = np.clip(300.0 - 44.0 * np.sin(np.deg2rad(lat_grid)) ** 2 + 0.0001 * msl_anom, 225.0, 312.0)
        sat_tcwv = 6.0 + 48.0 * np.exp(-((lat_grid / 28.0) ** 2))
        surf_rh = _sat(tcwv / np.maximum(sat_tcwv, 8.0) * 0.78 + 0.12 * low_48)
        rain_rate = _sat((np.maximum(0.0, liq - 0.05) * 2.5 + np.maximum(0.0, cape - 300.0) / 4000.0) * mid_48)
        rh_upper = _sat(0.20 + 0.72 * high_48 + 0.10 * _sat(ice * 4.0))
        t_upper_k = np.clip(t2m_k - 62.0 + 8.0 * np.sin(np.deg2rad(lat_grid)) ** 2, 195.0, 255.0)

        frames_maps.append({
            "layers": [low_hi, mid_hi, high_hi, np.sqrt(np.clip(lwp_hi, 0.0, 1.0))],
            "state": [np.sqrt(np.clip(ice, 0.0, 1.0)), np.sqrt(np.clip(cape / 4000.0, 0.0, 1.0)),
                      (u10 + 32.0) / 64.0, (v10 + 32.0) / 64.0],
            "sem": [closed_w, open_w, streets_w, conv_mid],
            "vert": [low_base, low_top, conn, cirrus_w],
            "aux": [(u500 + 50.0) / 100.0, (v500 + 50.0) / 100.0, surf_rh, np.sqrt(rain_rate)],
            "thermo": [(t2m_k - 210.0) / 120.0, rh_upper, (t_upper_k - 190.0) / 80.0, (msl_anom / 100.0 + 50.0) / 100.0],
        })
        raw_storms.append(_detect_cyclones_coarse(u10, v10, msl_anom, lat, lon))

    tracked = _track_storms(raw_storms)
    include_flow = not bool(getattr(args, "no_flow", False)) and len(frames_maps) > 1
    if include_flow:
        fres = getattr(args, "flow_res", (180, 90))
        n_f = len(frames_maps)
        for i in range(n_f):
            j = (i + 1) % n_f if args.periodic else min(i + 1, n_f - 1)
            fm0, fm1 = frames_maps[i], frames_maps[j]
            ul = (fm0["state"][2] - 0.5) * 64.0
            vl = (fm0["state"][3] - 0.5) * 64.0
            uh = (fm0["aux"][0] - 0.5) * 100.0
            vh = (fm0["aux"][1] - 0.5) * 100.0
            if i == j:
                zero = np.full((fres[1], fres[0]), 0.5, dtype=np.float32)
                fm0["flow"] = [zero, zero, zero, zero]
            else:
                fm0["flow"] = compute_flow_map(
                    fm0["layers"][0], fm0["layers"][2], fm1["layers"][0], fm1["layers"][2],
                    ul, vl, uh, vh, flow_res=fres,
                )
    map_res = {
        "layers": args.layers_res,
        "state": args.state_res,
        "sem": args.sem_res,
        "vert": args.vert_res,
        "aux": args.aux_res,
        "thermo": args.thermo_res,
    }
    if include_flow:
        map_res["flow"] = getattr(args, "flow_res", (180, 90))
    return write_asvr_v2(
        Path(args.out), map_res, frames_maps, tracked,
        dt_seconds=6 * 3600, periodic=bool(args.periodic), codec=args.codec, quant=args.quant,
    )


def build_1962_year(args: argparse.Namespace) -> dict:
    """Build full periodic 1,460-frame Jan 1-rotated 1962-1963 ASVR v2 archive."""
    from concurrent.futures import ThreadPoolExecutor
    _ensure_np()
    _ensure_cv2()
    era_dir = Path(args.era_dir)
    seam_path = Path(args.seam)
    full_dir = DISTILL / "runs" / "loop_1962_1963_365" / "full025"

    wb2_p = era_dir / "wb2_1962_1963.npz"
    if not wb2_p.exists():
        raise FileNotFoundError(f"Missing {wb2_p}; run tools/fetch_1962_year.py first")
    with np.load(wb2_p) as _wf:
        wb2 = {k: _wf[k] for k in _wf.files}
    start_all = dt.datetime(1962, 6, 21, 18, 0)
    n_all = 1581  # 1962-06-21T18 .. 1963-07-21T18 (30d pre-roll + 365d)
    n_ov = 121    # 30d overlap: indices [0..120] (1962) vs [1460..1580] (1963)
    n_loop = 1460 # exact 365.0 days at 6h

    # Load all 8 single-level ARCO (1581, 180, 360) float16 arrays
    arco_names = ("liquid", "ice", "cape", "blh", "cbh", "conv", "rain", "dew")
    arco = {}
    for vn in arco_names:
        fp = era_dir / f"arco_{vn}_180x360.npy"
        if not fp.exists():
            raise FileNotFoundError(f"Missing {fp}; run tools/fetch_1962_year.py first")
        arco[vn] = np.load(fp, mmap_mode="r")
        assert arco[vn].shape == (n_all, 180, 360), f"{vn}: {arco[vn].shape}"

    # Load Phase 3B graph-cut seam surface T_steps (180, 360)
    seam = np.load(seam_path)
    T_steps = seam["T_steps"].astype(np.float32)
    W_steps = float(seam["W_steps"])
    t_ov = np.arange(n_ov, dtype=np.float32)[:, None, None]
    u_ov = np.clip((t_ov - T_steps[None] + W_steps) / max(1e-4, 2.0 * W_steps), 0.0, 1.0)
    alpha_ov = (u_ov * u_ov * u_ov * (u_ov * (u_ov * 6.0 - 15.0) + 10.0)).astype(np.float32)

    # Static land mask on (180, 360)
    st = np.load(DISTILL / "data" / "static.npz")["static"].astype(np.float32)
    land_48 = np.clip((np.roll(st[0], st.shape[2] // 2, axis=1) - 0.35) / 0.30, 0.0, 1.0)
    land_180 = _resize_wrap(land_48, 360, 180)
    lat_180 = (89.5 - np.arange(180, dtype=np.float32)).astype(np.float32)
    lon_180 = (-179.5 + np.arange(360, dtype=np.float32)).astype(np.float32)

    def _frame_maps(idx: int) -> tuple[dict[str, list[np.ndarray]], list]:
        ts = start_all + dt.timedelta(hours=6 * idx)
        cov = np.load(full_dir / f"{ts.strftime('%Y-%m-%dT%H')}.npy")[:3, :720, :]
        cov = np.roll(cov, 720, axis=2).astype(np.float32) / 255.0
        u850 = _resize_wrap(wb2["u850"][idx], 360, 180)
        v850 = _resize_wrap(wb2["v850"][idx], 360, 180)
        u250 = _resize_wrap(wb2["u250"][idx], 360, 180)
        v250 = _resize_wrap(wb2["v250"][idx], 360, 180)
        t2m = _resize_wrap(wb2["t2m"][idx], 360, 180)
        msl = _resize_wrap(wb2["msl"][idx], 360, 180)
        u10 = _resize_wrap(wb2["u10"][idx], 360, 180)
        v10 = _resize_wrap(wb2["v10"][idx], 360, 180)
        fm = build_sl_wb2_maps(
            cov,
            blh_m=arco["blh"][idx].astype(np.float32),
            cbh_m=arco["cbh"][idx].astype(np.float32),
            liquid=arco["liquid"][idx].astype(np.float32),
            ice=arco["ice"][idx].astype(np.float32),
            cape=arco["cape"][idx].astype(np.float32),
            rain=arco["rain"][idx].astype(np.float32),
            conv=arco["conv"][idx].astype(np.float32),
            t2m_k=t2m,
            dew_k=arco["dew"][idx].astype(np.float32),
            mslp_pa=msl,
            u850=u850, v850=v850, u250=u250, v250=v250,
            land=land_180, lat_deg_1d=lat_180,
            layers_res=args.layers_res,
        )
        # Upgrade thermo upper-air channels with real WB2 t250 & q250 if present
        if "t250" in wb2 and "q250" in wb2:
            t250 = _resize_wrap(wb2["t250"][idx], 360, 180)
            q250 = _resize_wrap(wb2["q250"][idx], 360, 180)
            es_pa = 611.2 * np.exp(22.587 * (t250 - 273.15) / np.maximum(t250 - 0.55, 150.0))
            e_pa = q250 * 25000.0 / 0.622
            rh250 = _sat(e_pa / np.maximum(es_pa, 1e-3))
            fm["thermo"][1] = rh250
            fm["thermo"][2] = _sat((t250 - 190.0) / 80.0)
        # Detect cyclones using coarser stride for speed
        msl_c = _resize_wrap(msl, 96, 48, area=True)
        msl_anom = msl_c - np.median(msl_c)
        u10_c = _resize_wrap(u10, 96, 48, area=True)
        v10_c = _resize_wrap(v10, 96, 48, area=True)
        lat_c = np.linspace(88.125, -88.125, 48, dtype=np.float32)
        lon_c = np.linspace(-178.125, 178.125, 96, dtype=np.float32)
        storms = _detect_cyclones_coarse(u10_c, v10_c, msl_anom, lat_c, lon_c)
        return fm, storms

    map_res = {
        "layers": args.layers_res,
        "state": args.state_res,
        "sem": args.sem_res,
        "vert": args.vert_res,
        "aux": args.aux_res,
        "thermo": args.thermo_res,
    }

    print(f"Building 1,460 periodic loop frames (graph-cut seam across 30d July overlap)...", flush=True)
    # Loop timeline before Jan 1 rotation:
    #   m = 0 .. 1339  -> pure 1962-07-21T18 .. 1963-06-21T12 (idx = 120 + m)
    #   m = 1340..1459 -> overlap blend of Branch A (1963 tail idx = 1460+t) -> Branch B (1962 pre-roll idx = t)
    #                      where t = m - 1340 in [0..119]
    loop_maps: list[dict[str, list[np.ndarray]]] = []
    loop_storms: list[list] = []
    for m in range(n_loop):
        if m < 1340:
            fm, stms = _frame_maps(120 + m)
        else:
            t_i = m - 1340
            al = alpha_ov[t_i]
            if al.max() <= 1e-4:
                fm, stms = _frame_maps(1460 + t_i)
            elif al.min() >= 1.0 - 1e-4:
                fm, stms = _frame_maps(t_i)
            else:
                fma, sta = _frame_maps(1460 + t_i)
                fmb, stb = _frame_maps(t_i)
                fm = {}
                for k in ("layers", "state", "sem", "vert", "aux", "thermo"):
                    al_k = _resize_wrap(al, fma[k][0].shape[1], fma[k][0].shape[0])
                    fm[k] = [((1.0 - al_k) * ca + al_k * cb).astype(np.float32) for ca, cb in zip(fma[k], fmb[k])]
                stms = sta if float(al.mean()) < 0.5 else stb
        for k, (tw, th) in map_res.items():
            fm[k] = [_resize(c, tw, th) for c in fm[k]]
        loop_maps.append(fm)
        loop_storms.append(stms)
        if (m + 1) % 200 == 0 or m + 1 == n_loop:
            print(f"  built {m + 1}/{n_loop} frames", flush=True)

    # Rotate so frame 0 = 1963-01-01T00 (offset 653 steps from 1962-07-21T18)
    rot = 653
    loop_maps = loop_maps[rot:] + loop_maps[:rot]
    loop_storms = loop_storms[rot:] + loop_storms[:rot]
    tracked = _track_storms(loop_storms)

    include_flow = not bool(getattr(args, "no_flow", False))
    fres = getattr(args, "flow_res", (180, 90))
    if include_flow:
        print(f"Computing cycle-consistent DIS optical flow ({fres[0]}x{fres[1]}) for 1,460 periodic pairs...", flush=True)
        def _fl_job(i: int):
            j = (i + 1) % n_loop
            fm0, fm1 = loop_maps[i], loop_maps[j]
            ul = (fm0["state"][2] - 0.5) * 64.0
            vl = (fm0["state"][3] - 0.5) * 64.0
            uh = (fm0["aux"][0] - 0.5) * 100.0
            vh = (fm0["aux"][1] - 0.5) * 100.0
            return i, compute_flow_map(
                fm0["layers"][0], fm0["layers"][2], fm1["layers"][0], fm1["layers"][2],
                ul, vl, uh, vh, flow_res=fres,
            )
        with ThreadPoolExecutor(max_workers=8) as pool:
            for done, (i, fmap) in enumerate(pool.map(_fl_job, range(n_loop)), 1):
                loop_maps[i]["flow"] = fmap
                if done % 300 == 0 or done == n_loop:
                    print(f"  flow {done}/{n_loop}", flush=True)

    if include_flow:
        map_res["flow"] = fres
    print(f"Writing periodic yearly archive {args.out} (codec={args.codec}, quant={args.quant})...", flush=True)
    return write_asvr_v2(
        Path(args.out), map_res, loop_maps, tracked,
        dt_seconds=6 * 3600, periodic=True, codec=args.codec, quant=args.quant,
    )


def build_static_v2(args: argparse.Namespace) -> dict:
    _ensure_np()
    import os
    prev = os.getcwd()
    os.chdir(DISTILL)
    try:
        from replay_vertical import vertical_column
        from replay_semantics import coarse_semantics
        from replay_cyclone import detect as detect_cyclones
        col = vertical_column(args.hour)
        sem = coarse_semantics(col)
        storms_raw = detect_cyclones(args.hour)
    finally:
        os.chdir(prev)

    closed_w, open_w, streets_w = sem[0], sem[1], sem[3]
    lsum = np.maximum(closed_w + open_w + streets_w + sem[2], 1e-5)
    u_low, v_low = col["wind"][0, ..., 0], col["wind"][0, ..., 1]
    u_high, v_high = col["wind"][2, ..., 0], col["wind"][2, ..., 1]
    conn = np.clip(0.55 * col["bridge_lm"] + 0.45 * col["deep_column"], 0.0, 1.0)
    surf_rh = np.clip(0.55 + 0.40 * col["cover"][0], 0.0, 1.0)
    rain = np.clip(col["rain"] / 2.5e-5, 0.0, 1.0)
    t2m = np.full(col["cover"][0].shape, (288.0 - 210.0) / 120.0, dtype=np.float32)
    rh_u = np.clip(0.2 + 0.7 * col["cover"][2], 0.0, 1.0)
    t_u = np.full(col["cover"][0].shape, (220.0 - 190.0) / 80.0, dtype=np.float32)
    mslp = np.full(col["cover"][0].shape, 0.5, dtype=np.float32)

    fm = {
        "layers": [col["cover"][0], col["cover"][1], col["cover"][2], np.sqrt(np.clip(col["liquid"], 0.0, 1.0))],
        "state": [np.sqrt(np.clip(col["ice"], 0.0, 1.0)), np.sqrt(np.clip(col["cape"] / 4000.0, 0.0, 1.0)),
                  (u_low + 32.0) / 64.0, (v_low + 32.0) / 64.0],
        "sem": [closed_w / lsum, open_w / lsum, streets_w / lsum, sem[5]],
        "vert": [col["base_km"][0] / 3.0, col["top_km"][0] / 4.5, conn, sem[6]],
        "aux": [(u_high + 50.0) / 100.0, (v_high + 50.0) / 100.0, surf_rh, np.sqrt(rain)],
        "thermo": [t2m, rh_u, t_u, mslp],
    }
    storms = []
    for speed, cx, cy, peak, heading in storms_raw[:8]:
        lon_deg = cx * 0.5 - 180.0
        lat_deg = 90.0 - cy * 0.5
        center = _geo_xyz(lon_deg, lat_deg)
        lon, lat = np.deg2rad(lon_deg), np.deg2rad(lat_deg)
        east = np.array([-np.sin(lon), 0.0, np.cos(lon)], dtype=np.float32)
        north = np.array([-np.cos(lon) * np.sin(lat), np.cos(lat), -np.sin(lon) * np.sin(lat)], dtype=np.float32)
        axis = east * float(np.cos(heading)) + north * float(np.sin(heading))
        axis /= max(float(np.linalg.norm(axis)), 1e-6)
        storms.append((center, float(peak), axis, float(np.clip(speed * 0.80, 12.0, 28.0))))

    map_res = {
        "layers": args.layers_res,
        "state": args.state_res,
        "sem": args.sem_res,
        "vert": args.vert_res,
        "aux": args.aux_res,
        "thermo": args.thermo_res,
    }
    return write_asvr_v2(Path(args.out), map_res, [fm], [storms], dt_seconds=21600, periodic=False, codec=args.codec, quant=args.quant)


def inspect_asvr(path: Path) -> dict:
    data = path.read_bytes()
    hdr = struct.unpack_from(HDR_FMT, data, 0)
    magic, ver, flags, codec, fc, dt_s, mc, _, ep, per, idx_off, _ = hdr
    assert magic == b"ASVR", f"Bad magic: {magic!r}"
    if ver == 1:
        _, _, w, h = struct.unpack_from("<4s3I", data, 0)
        return {"format": "ASVR-v1", "width": w, "height": h, "bytes": len(data)}
    assert ver == 2
    maps = []
    pos = struct.calcsize(HDR_FMT)
    for _ in range(mc):
        mid, w, h, fmt, _ = struct.unpack_from(DESC_FMT, data, pos)
        maps.append({"mapId": mid, "res": f"{w}x{h}", "format": fmt})
        pos += struct.calcsize(DESC_FMT)
    comp_sizes = []
    storm_counts = []
    for i in range(fc):
        off, csz, rsz, sc, *_ = struct.unpack_from("<Q5I2I", data, idx_off + i * 288)
        comp_sizes.append(csz)
        storm_counts.append(sc)
    return {
        "format": "ASVR-v2",
        "path": str(path),
        "bytes": len(data),
        "frames": fc,
        "dt_seconds": dt_s,
        "periodic": bool(flags & 1),
        "codec": {0: "raw", 1: "zlib", 2: "zlib-paeth"}.get(codec, f"unknown({codec})"),
        "maps": maps,
        "avg_comp_bytes": round(sum(comp_sizes) / max(1, len(comp_sizes))),
        "projected_1yr_6h_mib": round((sum(comp_sizes) / max(1, len(comp_sizes))) * 1460 / 1048576, 1),
        "storm_counts": storm_counts[:10],
    }


def main():
    ap = argparse.ArgumentParser(description="Pack/inspect hybrid-resolution ASVR v2 archives.")
    ap.add_argument("--mode", choices=("1962-week", "1962-year", "static-v2"), default="1962-week")
    ap.add_argument("--hour", type=int, default=48)
    ap.add_argument("--frames", type=int, default=29, help="Number of 6-hourly frames for 1962-week (29 = 7 days).")
    ap.add_argument("--periodic", action="store_true", help="Mark archive as periodic loop.")
    ap.add_argument("--era-dir", default=".build/replay/era5_1962_1963", help="Cached WB2+ARCO directory for 1962-year.")
    ap.add_argument("--seam", default=".build/runs/phase3_seam/seam_1962_1963.npz", help="Graph-cut seam npz for 1962-year.")
    ap.add_argument("--codec", choices=("zlib-paeth", "zlib", "raw"), default="zlib-paeth")
    ap.add_argument("--quant", choices=("none", "light", "med"), default="none",
                    help="Optional bit-mask quantization (default: none / lossless).")
    ap.add_argument("--layers-res", type=parse_res, default=(360, 180))
    ap.add_argument("--sem-res", type=parse_res, default=(360, 180))
    ap.add_argument("--state-res", type=parse_res, default=(180, 90))
    ap.add_argument("--vert-res", type=parse_res, default=(180, 90))
    ap.add_argument("--aux-res", type=parse_res, default=(180, 90))
    ap.add_argument("--thermo-res", type=parse_res, default=(90, 45))
    ap.add_argument("--flow-res", type=parse_res, default=(180, 90))
    ap.add_argument("--no-flow", action="store_true", help="Omit ASVR_MAP_FLOW.")
    ap.add_argument("--out", default=".build/replay/proto_1962_week.asvr")
    ap.add_argument("--inspect", default=None)
    args = ap.parse_args()

    if args.inspect:
        print(json.dumps(inspect_asvr(Path(args.inspect)), indent=2))
        return
    if args.mode == "1962-week":
        info = build_1962_week(args)
    elif args.mode == "1962-year":
        info = build_1962_year(args)
    else:
        info = build_static_v2(args)
    print(json.dumps(info, indent=2))


if __name__ == "__main__":
    main()
