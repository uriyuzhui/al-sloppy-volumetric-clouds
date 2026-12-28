"""Resumable downloader for WB2 + single-level ARCO ERA5 replay archives.

Outputs compact arrays under --out-dir (default: .build/replay/era5_<start>_<end>):
  metadata.json                  start timestamp, loop/overlap days, resolutions
  wb2.npz                        (N, 64, 128) float32 + land_sea_mask ("lsm")
  arco_<var>_180x360.npy         (N, 180, 360) float16/float32, N->S, -180..+180
  arco_{lcc,mcc,hcc}_<H>x<W>.npy (N, H, W) uint8 (0..255), N->S, -180..+180

Shards (50 frames each) are stored atomically so interrupted runs resume cleanly.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import datetime as dt
import http.client
import json
from pathlib import Path
import ssl
import sys
import threading
import time

REPO = Path(__file__).resolve().parents[1]
_DEPS = REPO / ".build" / "deps"
if _DEPS.is_dir():
    sys.path.insert(0, str(_DEPS))

import cv2
import numpy as np
from numcodecs import Blosc

ARCO_HOST = "storage.googleapis.com"
ARCO_PREFIX = "/gcp-public-data-arco-era5/ar/full_37-1h-0p25deg-chunk-1.zarr-v3/"
WB2_PREFIX = "/weatherbench2/datasets/era5/1959-2022-6h-128x64_equiangular_with_poles_conservative.zarr/"
WB2_FALLBACK_LEVELS = (50, 100, 150, 200, 250, 300, 400, 500, 600, 700, 850, 925, 1000)

EPOCH_ARCO = dt.datetime(1900, 1, 1, 0, 0)
EPOCH_WB2 = dt.datetime(1959, 1, 2, 0, 0)  # verified dynamically from WB2 time/0 (t[0]=24h since 1959-01-01)

ARCO_VARS = {
    "liquid": "total_column_cloud_liquid_water",
    "ice": "total_column_cloud_ice_water",
    "cape": "convective_available_potential_energy",
    "blh": "boundary_layer_height",
    "cbh": "cloud_base_height",
    "conv": "convective_precipitation",
    "rain": "large_scale_precipitation",
    "dew": "2m_dewpoint_temperature",
}

ARCO_COVER_VARS = {
    "lcc": "low_cloud_cover",
    "mcc": "medium_cloud_cover",
    "hcc": "high_cloud_cover",
}

_TLS = threading.local()
_BLOSC = Blosc()
_SSL_CTX = ssl.create_default_context()


def parse_res(s: str) -> tuple[int, int]:
    parts = s.lower().split("x")
    if len(parts) != 2:
        raise argparse.ArgumentTypeError(f"Expected WxH, got {s!r}")
    w, h = int(parts[0]), int(parts[1])
    if w < 8 or h < 4 or w > 4096 or h > 2048:
        raise argparse.ArgumentTypeError(f"Invalid resolution {w}x{h}")
    return w, h


def parse_stamp(s: str) -> dt.datetime:
    try:
        return dt.datetime.strptime(s, "%Y-%m-%dT%H")
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"Expected YYYY-MM-DDTHH, got {s!r}") from exc


def _http_get(path: str, retries: int = 5, timeout: int = 45) -> bytes:
    """Thread-local keep-alive HTTPS GET with exponential backoff."""
    last = None
    for attempt in range(retries):
        try:
            conn = getattr(_TLS, "conn", None)
            if conn is None:
                conn = http.client.HTTPSConnection(ARCO_HOST, 443, timeout=timeout, context=_SSL_CTX)
                _TLS.conn = conn
            conn.request("GET", path, headers={"Connection": "keep-alive"})
            resp = conn.getresponse()
            body = resp.read()
            if resp.status == 200 and body:
                return body
            last = RuntimeError(f"HTTP {resp.status} for {path} ({len(body)} B)")
            conn.close()
            _TLS.conn = None
        except Exception as exc:
            last = exc
            conn = getattr(_TLS, "conn", None)
            if conn is not None:
                try:
                    conn.close()
                except Exception:
                    pass
                _TLS.conn = None
        if attempt + 1 < retries:
            time.sleep(min(15.0, 0.7 * (2 ** attempt)))
    raise RuntimeError(f"Failed GET {path}: {last}")


def _decode_blosc_f4(raw: bytes, shape: tuple[int, ...]) -> np.ndarray:
    buf = _BLOSC.decode(raw)
    return np.frombuffer(buf, dtype="<f4").reshape(shape)


def _reorient_wb2(arr: np.ndarray) -> np.ndarray:
    """Convert WB2 (..., lon=128 [0..360], lat=64 [S->N]) -> (..., lat=64 [N->S], lon=128 [-180..+180])."""
    a = np.swapaxes(arr, -1, -2)  # (..., lat, lon)
    a = a[..., ::-1, :]           # N -> S
    a = np.roll(a, a.shape[-1] // 2, axis=-1)  # -180 .. +180
    return np.ascontiguousarray(a, dtype=np.float32)


def _fetch_wb2_levels() -> np.ndarray:
    """Fetch WB2 pressure-level coordinate array directly from GCS zarr metadata."""
    try:
        raw = _http_get(f"{WB2_PREFIX}level/0", retries=3, timeout=20)
        buf = _BLOSC.decode(raw)
        levels = np.frombuffer(buf, dtype="<i8")
        if levels.size == 13 and int(850) in levels and int(500) in levels and int(250) in levels:
            return levels
    except Exception as exc:
        print(f"  [WB2] level/0 fetch failed ({exc}); using standard 13-level order", flush=True)
    return np.asarray(WB2_FALLBACK_LEVELS, dtype=np.int64)


def fetch_wb2(out_dir: Path, start: dt.datetime, n_frames: int) -> Path:
    out_path = out_dir / "wb2.npz"
    if out_path.exists():
        print(f"[WB2] Cached {out_path.name} ({out_path.stat().st_size / 1e6:.1f} MB)")
        return out_path

    # Dynamically verify WB2 time/0 origin (starts at 1959-01-02T00 = 24h)
    t_raw = _http_get(f"{WB2_PREFIX}time/0")
    t_arr = np.frombuffer(_BLOSC.decode(t_raw), dtype="<i8")
    wb2_origin = dt.datetime(1959, 1, 1, 0, 0) + dt.timedelta(hours=int(t_arr[0]))
    if wb2_origin != EPOCH_WB2:
        print(f"  [WB2] Note: detected origin {wb2_origin} (expected {EPOCH_WB2})", flush=True)

    delta_s = (start - wb2_origin).total_seconds()
    if delta_s % (6 * 3600) != 0:
        raise ValueError(f"Start timestamp {start} is not aligned to a 6-hour WB2 boundary from {wb2_origin}")
    i0 = int(delta_s // (6 * 3600))
    if i0 < 0:
        raise ValueError(
            f"Requested start {start} precedes WB2 1959-2022 archive origin ({wb2_origin})."
        )
    i1 = i0 + n_frames  # exclusive
    end_ts = start + dt.timedelta(hours=6 * (n_frames - 1))
    print(f"[WB2] Fetching {start:%Y-%m-%dT%H} .. {end_ts:%Y-%m-%dT%H} ({n_frames} frames)...", flush=True)

    levels = _fetch_wb2_levels()
    idx_850 = int(np.where(levels == 850)[0][0])
    idx_500 = int(np.where(levels == 500)[0][0])
    idx_250 = int(np.where(levels == 250)[0][0])

    c0, c1 = i0 // 40, (i1 - 1) // 40
    print(f"  WB2 steps [{i0}..{i1-1}] -> chunks [{c0}..{c1}] ({c1-c0+1} chunks)", flush=True)

    surf_vars = {
        "t2m": "2m_temperature",
        "msl": "mean_sea_level_pressure",
        "u10": "10m_u_component_of_wind",
        "v10": "10m_v_component_of_wind",
    }
    pl_vars = {
        "u": ("u_component_of_wind", {"u850": idx_850, "u500": idx_500, "u250": idx_250}),
        "v": ("v_component_of_wind", {"v850": idx_850, "v500": idx_500, "v250": idx_250}),
        "t": ("temperature", {"t250": idx_250}),
        "q": ("specific_humidity", {"q250": idx_250}),
    }

    arrays: dict[str, np.ndarray] = {}
    for k in surf_vars:
        arrays[k] = np.empty((n_frames, 64, 128), dtype=np.float32)
    for _, (_, mapping) in pl_vars.items():
        for k in mapping:
            arrays[k] = np.empty((n_frames, 64, 128), dtype=np.float32)

    def _job_surf(short: str, zname: str, ci: int):
        raw = _http_get(f"{WB2_PREFIX}{zname}/{ci}.0.0")
        a = _decode_blosc_f4(raw, (40, 128, 64))
        return ("surf", short, ci, _reorient_wb2(a))

    def _job_pl(key: str, zname: str, mapping: dict[str, int], ci: int):
        raw = _http_get(f"{WB2_PREFIX}{zname}/{ci}.0.0.0")
        a = _decode_blosc_f4(raw, (40, 13, 128, 64))
        out = {sn: _reorient_wb2(a[:, li, :, :]) for sn, li in mapping.items()}
        return ("pl", key, ci, out)

    t0 = time.perf_counter()
    with ThreadPoolExecutor(max_workers=12) as pool:
        futs = []
        for ci in range(c0, c1 + 1):
            for s, zn in surf_vars.items():
                futs.append(pool.submit(_job_surf, s, zn, ci))
            for k, (zn, mp) in pl_vars.items():
                futs.append(pool.submit(_job_pl, k, zn, mp, ci))
        for fut in as_completed(futs):
            kind, key, ci, data = fut.result()
            gs, ge = max(i0, ci * 40), min(i1, (ci + 1) * 40)
            ls, le = gs - ci * 40, ge - ci * 40
            ds, de = gs - i0, ge - i0
            if kind == "surf":
                arrays[key][ds:de] = data[ls:le]
            else:
                for sn, arr in data.items():
                    arrays[sn][ds:de] = arr[ls:le]

    # Fetch and store WB2 land_sea_mask (Sahara=+20N,+15E, mid-Pacific=0N,-140W)
    lsm_raw = _http_get(f"{WB2_PREFIX}land_sea_mask/0.0")
    lsm = _reorient_wb2(_decode_blosc_f4(lsm_raw, (128, 64)))
    if not (lsm[24, 69] > 0.85 and lsm[32, 14] < 0.10):
        raise RuntimeError(f"WB2 lsm orientation check failed: Sahara={lsm[24,69]}, Pac={lsm[32,14]}")
    arrays["lsm"] = lsm

    # Self-contained physical sanity checks
    for k, arr in arrays.items():
        if not np.isfinite(arr).all():
            raise RuntimeError(f"WB2 variable {k!r} contains non-finite values")
    trop_t2m = float(arrays["t2m"][:, 28:36, :].mean())
    polar_t2m = float(0.5 * (arrays["t2m"][:, :6, :].mean() + arrays["t2m"][:, -6:, :].mean()))
    if trop_t2m <= polar_t2m + 15.0:
        raise RuntimeError(f"WB2 t2m latitude check failed: trop={trop_t2m:.1f}K polar={polar_t2m:.1f}K")
    print(
        f"  WB2 origin={wb2_origin} | lsm Sahara={lsm[24,69]:.2f}, mid-Pac={lsm[32,14]:.2f} | "
        f"t2m trop={trop_t2m:.1f}K polar={polar_t2m:.1f}K (PASS)",
        flush=True,
    )

    tmp = out_path.with_suffix(".tmp.npz")
    np.savez_compressed(tmp, **arrays)
    tmp.replace(out_path)
    print(f"[WB2] Saved {out_path.name} ({out_path.stat().st_size / 1e6:.1f} MB) in {time.perf_counter() - t0:.1f}s", flush=True)
    return out_path


def _downsample_arco_frame(raw: bytes, var_short: str, target_res: tuple[int, int]) -> np.ndarray:
    a = _decode_blosc_f4(raw, (1, 721, 1440))[0, :720, :]
    a = np.roll(a, 720, axis=1)  # 0..360 -> -180..+180
    tw, th = target_res
    if var_short in ARCO_COVER_VARS:
        a = np.nan_to_num(a, nan=0.0, posinf=1.0, neginf=0.0)
        lo = cv2.resize(a.astype(np.float32), (tw, th), interpolation=cv2.INTER_AREA) if (tw, th) != (1440, 720) else a.astype(np.float32)
        return np.rint(np.clip(lo, 0.0, 1.0) * 255.0).astype(np.uint8)
    # Replace NaNs in cloud_base_height with -1 sentinel so float16 stays clean
    if var_short == "cbh":
        a = np.where(np.isfinite(a), a, -1.0)
    else:
        a = np.nan_to_num(a, nan=0.0, posinf=0.0, neginf=0.0)
    lo = cv2.resize(a.astype(np.float32), (tw, th), interpolation=cv2.INTER_AREA)
    # Clamp tiny negative values on non-negative physical quantities
    if var_short in ("liquid", "ice", "cape", "blh", "rain", "conv"):
        lo = np.maximum(0.0, lo)
    dt_store = np.float32 if var_short in ("rain", "conv", "liquid", "ice") else np.float16
    return lo.astype(dt_store)


def _check_arco_values(short: str, arr: np.ndarray) -> None:
    if short in ARCO_COVER_VARS:
        return
    if not np.isfinite(arr).all():
        raise RuntimeError(f"ARCO {short!r} contains non-finite values")
    if short in ("liquid", "ice", "cape", "blh", "rain", "conv") and float(arr.min()) < 0.0:
        raise RuntimeError(f"ARCO {short!r} has negative values: min={float(arr.min())}")


def fetch_arco_var(
    out_dir: Path,
    short: str,
    zname: str,
    start: dt.datetime,
    n_frames: int,
    target_res: tuple[int, int] = (360, 180),
    workers: int = 16,
    shard_sz: int = 50,
) -> Path:
    tw, th = target_res
    final_path = out_dir / f"arco_{short}_{th}x{tw}.npy"
    if final_path.exists():
        print(f"[ARCO {short}] Cached {final_path.name} ({final_path.stat().st_size / 1e6:.1f} MB)", flush=True)
        return final_path

    if short in ARCO_COVER_VARS:
        dt_store = np.uint8
    elif short in ("rain", "conv", "liquid", "ice"):
        dt_store = np.float32
    else:
        dt_store = np.float16

    sdir = out_dir / "shards" / short
    sdir.mkdir(parents=True, exist_ok=True)
    n_shards = (n_frames + shard_sz - 1) // shard_sz
    t_var = time.perf_counter()
    bytes_dl = 0

    for si in range(n_shards):
        sp = sdir / f"s{si:03d}.npy"
        if sp.exists():
            continue
        i0 = si * shard_sz
        i1 = min(n_frames, i0 + shard_sz)
        shard = np.empty((i1 - i0, th, tw), dtype=dt_store)

        def _get_one(idx: int) -> tuple[int, np.ndarray, int]:
            ts = start + dt.timedelta(hours=6 * idx)
            hr = int((ts - EPOCH_ARCO).total_seconds() // 3600)
            raw = _http_get(f"{ARCO_PREFIX}{zname}/{hr}.0.0")
            return idx - i0, _downsample_arco_frame(raw, short, target_res), len(raw)

        with ThreadPoolExecutor(max_workers=workers) as pool:
            futs = [pool.submit(_get_one, idx) for idx in range(i0, i1)]
            for fut in as_completed(futs):
                li, arr, nbytes = fut.result()
                shard[li] = arr
                bytes_dl += nbytes

        _check_arco_values(short, shard)
        tmp = sp.with_suffix(".tmp.npy")
        np.save(tmp, shard)
        tmp.replace(sp)
        elapsed = max(time.perf_counter() - t_var, 0.1)
        done_fr = i1
        rate = bytes_dl / 1e6 / elapsed
        eta_m = (elapsed / max(1, done_fr)) * (n_frames - done_fr) / 60.0
        print(f"  [ARCO {short}] shard {si+1}/{n_shards} ({done_fr}/{n_frames})  {rate:.2f} MB/s  ETA {eta_m:.1f}m", flush=True)

    # Assemble single mmap-friendly .npy file and prune shards
    full = np.empty((n_frames, th, tw), dtype=dt_store)
    for si in range(n_shards):
        i0 = si * shard_sz
        part = np.load(sdir / f"s{si:03d}.npy")
        full[i0 : i0 + part.shape[0]] = part
    _check_arco_values(short, full)
    tmp_f = final_path.with_suffix(".tmp.npy")
    np.save(tmp_f, full)
    tmp_f.replace(final_path)
    for p in sdir.glob("*.npy"):
        p.unlink(missing_ok=True)
    try:
        sdir.rmdir()
    except OSError:
        pass
    print(f"[ARCO {short}] DONE {final_path.name} ({final_path.stat().st_size / 1e6:.1f} MB) in {(time.perf_counter() - t_var)/60:.1f}m", flush=True)
    return final_path


def _write_metadata(
    out_dir: Path,
    start: dt.datetime,
    loop_days: int,
    overlap_days: int,
    n_frames: int,
    cover_res: tuple[int, int],
) -> None:
    meta = {
        "start": start.strftime("%Y-%m-%dT%H"),
        "loop_days": loop_days,
        "overlap_days": overlap_days,
        "dt_hours": 6,
        "n_frames": n_frames,
        "wb2_file": "wb2.npz",
        "cover_res": [cover_res[0], cover_res[1]],
        "arco_res": [360, 180],
    }
    meta_path = out_dir / "metadata.json"
    meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser(description="Fetch resumable WB2 + single-level ARCO ERA5 data for ASVR v2 replay.")
    ap.add_argument("--year", type=int, default=None, help="Shorthand start year (sets --start <year>-06-21T18).")
    ap.add_argument("--start", type=parse_stamp, default=None, help="UTC start timestamp YYYY-MM-DDTHH (overrides --year).")
    ap.add_argument("--loop-days", type=int, default=365, help="Target periodic loop length in days (default: 365).")
    ap.add_argument("--overlap-days", type=int, default=30, help="Annual seam overlap window in days (default: 30).")
    ap.add_argument("--out-dir", default=None, help="Output directory (default: .build/replay/era5_<start_y>_<end_y>).")
    ap.add_argument("--cover-res", type=parse_res, default=(360, 180), help="Target WxH for lcc/mcc/hcc (default: 360x180).")
    ap.add_argument("--workers", type=int, default=16)
    ap.add_argument("--skip-wb2", action="store_true", help="Skip WB2 download.")
    ap.add_argument("--skip-arco", action="store_true", help="Skip the 8 single-level ARCO variables.")
    ap.add_argument("--skip-cover", action="store_true", help="Skip ARCO lcc/mcc/hcc cloud cover layers.")
    ap.add_argument("--only", default=None, help="Comma-separated subset of vars (wb2, lcc/mcc/hcc, or ARCO vars).")
    args = ap.parse_args()

    if args.start is not None:
        start = args.start
    elif args.year is not None:
        start = dt.datetime(args.year, 6, 21, 18, 0)
    else:
        start = dt.datetime(1962, 6, 21, 18, 0)

    if args.loop_days < 1 or args.overlap_days < 0:
        raise ValueError("--loop-days must be >= 1 and --overlap-days must be >= 0")

    n_frames = (args.loop_days + args.overlap_days) * 4 + 1
    end_ts = start + dt.timedelta(hours=6 * (n_frames - 1))
    if args.out_dir is not None:
        out_dir = Path(args.out_dir)
    else:
        out_dir = REPO / ".build" / "replay" / f"era5_{start.year}_{start.year + 1}"
    out_dir.mkdir(parents=True, exist_ok=True)

    print(
        f"ERA5 target: {start:%Y-%m-%dT%H} .. {end_ts:%Y-%m-%dT%H} "
        f"(loop={args.loop_days}d, overlap={args.overlap_days}d, n_frames={n_frames}) -> {out_dir}",
        flush=True,
    )
    _write_metadata(out_dir, start, args.loop_days, args.overlap_days, n_frames, args.cover_res)

    all_known = {"wb2", *ARCO_VARS.keys(), *ARCO_COVER_VARS.keys()}
    if args.only:
        chosen = [v.strip() for v in args.only.split(",") if v.strip()]
        unknown = [v for v in chosen if v not in all_known]
        if unknown:
            raise ValueError(f"Unknown var(s) {unknown}; choose from {sorted(all_known)}")
        do_wb2 = "wb2" in chosen and not args.skip_wb2
        do_arco = [v for v in chosen if v in ARCO_VARS] if not args.skip_arco else []
        do_cover = [v for v in chosen if v in ARCO_COVER_VARS] if not args.skip_cover else []
    else:
        do_wb2 = not args.skip_wb2
        do_arco = [] if args.skip_arco else list(ARCO_VARS.keys())
        do_cover = [] if args.skip_cover else list(ARCO_COVER_VARS.keys())

    if do_wb2:
        fetch_wb2(out_dir, start, n_frames)
    for vn in do_arco:
        fetch_arco_var(out_dir, vn, ARCO_VARS[vn], start, n_frames, target_res=(360, 180), workers=args.workers)
    for vn in do_cover:
        fetch_arco_var(out_dir, vn, ARCO_COVER_VARS[vn], start, n_frames, target_res=args.cover_res, workers=args.workers)

    print("ERA5 downloads complete!", flush=True)


if __name__ == "__main__":
    main()
