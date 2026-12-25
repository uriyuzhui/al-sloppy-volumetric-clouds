"""Resumable downloader for 1962-06-21T18 .. 1963-07-21T18 WB2 + single-level ARCO ERA5.

Outputs compact float16/float32 arrays under .build/replay/era5_1962_1963/:
  wb2_1962_1963.npz              (1581, 64, 128) north-first, -180..+180 deg
  arco_<var>_180x360.npy         (1581, 180, 360) float16, north-first, -180..+180 deg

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
DISTILL = REPO.parent / "ksp-volumetric-clouds-fcn3-distill"
sys.path.insert(0, str(DISTILL / "src"))
sys.path.insert(0, str(DISTILL / "runs" / "replay_deps"))
sys.path.insert(0, str(REPO / ".build" / "deps"))

import cv2
import numpy as np
from numcodecs import Blosc

ARCO_HOST = "storage.googleapis.com"
ARCO_PREFIX = "/gcp-public-data-arco-era5/ar/full_37-1h-0p25deg-chunk-1.zarr-v3/"
WB2_PREFIX = "/weatherbench2/datasets/era5/1959-2022-6h-128x64_equiangular_with_poles_conservative.zarr/"

START = dt.datetime(1962, 6, 21, 18, 0)
N_FRAMES = 1581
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

_TLS = threading.local()
_BLOSC = Blosc()
_SSL_CTX = ssl.create_default_context()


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


def fetch_wb2(out_dir: Path) -> Path:
    out_path = out_dir / "wb2_1962_1963.npz"
    if out_path.exists():
        print(f"[WB2] Cached {out_path.name} ({out_path.stat().st_size / 1e6:.1f} MB)")
        return out_path
    print("[WB2] Fetching 1962-06-21T18 .. 1963-07-21T18 (41 chunks)...", flush=True)
    coords = json.loads((DISTILL / "data/cache/wb2_128_coordinates.json").read_text(encoding="utf-8"))
    levels = np.asarray(coords["level"], dtype=np.int64)
    idx_850 = int(np.where(levels == 850)[0][0])
    idx_500 = int(np.where(levels == 500)[0][0])
    idx_250 = int(np.where(levels == 250)[0][0])

    i0 = int((START - EPOCH_WB2).total_seconds() // (6 * 3600))
    i1 = i0 + N_FRAMES  # exclusive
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
        arrays[k] = np.empty((N_FRAMES, 64, 128), dtype=np.float32)
    for _, (_, mapping) in pl_vars.items():
        for k in mapping:
            arrays[k] = np.empty((N_FRAMES, 64, 128), dtype=np.float32)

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

    # Dynamically verify WB2 time/0 origin (starts at 1959-01-02T00 = 24h)
    t_raw = _http_get(f"{WB2_PREFIX}time/0")
    t_arr = np.frombuffer(_BLOSC.decode(t_raw), dtype="<i8")
    wb2_origin = dt.datetime(1959, 1, 1, 0, 0) + dt.timedelta(hours=int(t_arr[0]))
    assert wb2_origin == EPOCH_WB2, f"Unexpected WB2 origin: {wb2_origin}"

    # Verify WB2 orientation directly using land_sea_mask (Sahara=+20N,+15E, mid-Pacific=0N,-140W)
    lsm_raw = _http_get(f"{WB2_PREFIX}land_sea_mask/0.0")
    lsm = _reorient_wb2(_decode_blosc_f4(lsm_raw, (128, 64)))
    assert lsm[24, 69] > 0.85 and lsm[32, 14] < 0.1, f"WB2 lsm check failed: Sahara={lsm[24,69]}, Pac={lsm[32,14]}"
    print(f"  WB2 origin={wb2_origin} | lsm Sahara={lsm[24,69]:.2f}, mid-Pac={lsm[32,14]:.2f} (PASS -180..+180 N->S)", flush=True)

    # Cross-check vs cached 1962-07-16T00.npz (u10/v10 are -180..+180; legacy npz u500/v500 were unrolled 0..360)
    ref_stamp = dt.datetime(1962, 7, 16, 0, 0)
    ri = int((ref_stamp - START).total_seconds() // (6 * 3600))
    ref = np.load(DISTILL / "data/points/1962-07-16T00.npz")["fields"].astype(np.float32)
    for sn, rf, min_c in (("u10", ref[5], 0.92), ("v10", ref[6], 0.92)):
        up = cv2.resize(arrays[sn][ri], (96, 48), interpolation=cv2.INTER_AREA)
        corr = float(np.corrcoef(up.ravel(), rf.ravel())[0, 1])
        print(f"  WB2 align check 1962-07-16T00 {sn}: corr={corr:.4f}", flush=True)
        assert corr > min_c, f"WB2 {sn} alignment failed: {corr:.4f}"
    msl_anom_r = cv2.resize(arrays["msl"][ri] - np.mean(arrays["msl"][ri]), (96, 48), interpolation=cv2.INTER_AREA)
    c_msl = float(np.corrcoef(msl_anom_r.ravel(), ref[4].ravel())[0, 1])
    print(f"  WB2 align check 1962-07-16T00 msl: corr={c_msl:.4f}", flush=True)
    assert c_msl > 0.94, f"WB2 msl alignment failed: {c_msl:.4f}"

    tmp = out_path.with_suffix(".tmp.npz")
    np.savez_compressed(tmp, **arrays)
    tmp.replace(out_path)
    print(f"[WB2] Saved {out_path.name} ({out_path.stat().st_size / 1e6:.1f} MB) in {time.perf_counter() - t0:.1f}s", flush=True)
    return out_path


def _downsample_arco_frame(raw: bytes, var_short: str) -> np.ndarray:
    a = _decode_blosc_f4(raw, (1, 721, 1440))[0, :720, :]
    a = np.roll(a, 720, axis=1)  # 0..360 -> -180..+180
    # Replace NaNs in cloud_base_height with -1 sentinel so float16 stays clean
    if var_short == "cbh":
        a = np.where(np.isfinite(a), a, -1.0)
    else:
        a = np.nan_to_num(a, nan=0.0, posinf=0.0, neginf=0.0)
    lo = cv2.resize(a.astype(np.float32), (360, 180), interpolation=cv2.INTER_AREA)
    # Clamp tiny negative values on non-negative physical quantities
    if var_short in ("liquid", "ice", "cape", "blh", "rain", "conv"):
        lo = np.maximum(0.0, lo)
    dt_store = np.float32 if var_short in ("rain", "conv", "liquid", "ice") else np.float16
    return lo.astype(dt_store)


def fetch_arco_var(out_dir: Path, short: str, zname: str, workers: int = 16, shard_sz: int = 50) -> Path:
    final_path = out_dir / f"arco_{short}_180x360.npy"
    if final_path.exists():
        print(f"[ARCO {short}] Cached {final_path.name} ({final_path.stat().st_size / 1e6:.1f} MB)", flush=True)
        return final_path

    # Quick alignment check on 1962-07-16T00 for fields present in data/points
    ref_map = {"liquid": 9, "ice": 10, "cape": 11}
    if short in ref_map:
        ref_dt = dt.datetime(1962, 7, 16, 0, 0)
        hr = int((ref_dt - EPOCH_ARCO).total_seconds() // 3600)
        test_arr = _downsample_arco_frame(_http_get(f"{ARCO_PREFIX}{zname}/{hr}.0.0"), short).astype(np.float32)
        test_48 = cv2.resize(test_arr, (96, 48), interpolation=cv2.INTER_AREA)
        ref_48 = np.load(DISTILL / "data/points/1962-07-16T00.npz")["fields"][ref_map[short]].astype(np.float32)
        corr = float(np.corrcoef(test_48.ravel(), ref_48.ravel())[0, 1])
        print(f"[ARCO {short}] align check 1962-07-16T00: corr={corr:.4f}", flush=True)
        assert corr > 0.94, f"ARCO {short} alignment failed: {corr:.4f}"

    dt_store = np.float32 if short in ("rain", "conv", "liquid", "ice") else np.float16
    sdir = out_dir / "shards" / short
    sdir.mkdir(parents=True, exist_ok=True)
    n_shards = (N_FRAMES + shard_sz - 1) // shard_sz
    t_var = time.perf_counter()
    bytes_dl = 0

    for si in range(n_shards):
        sp = sdir / f"s{si:03d}.npy"
        if sp.exists():
            continue
        i0 = si * shard_sz
        i1 = min(N_FRAMES, i0 + shard_sz)
        shard = np.empty((i1 - i0, 180, 360), dtype=dt_store)

        def _get_one(idx: int) -> tuple[int, np.ndarray, int]:
            ts = START + dt.timedelta(hours=6 * idx)
            hr = int((ts - EPOCH_ARCO).total_seconds() // 3600)
            raw = _http_get(f"{ARCO_PREFIX}{zname}/{hr}.0.0")
            return idx - i0, _downsample_arco_frame(raw, short), len(raw)

        with ThreadPoolExecutor(max_workers=workers) as pool:
            futs = [pool.submit(_get_one, idx) for idx in range(i0, i1)]
            for fut in as_completed(futs):
                li, arr, nbytes = fut.result()
                shard[li] = arr
                bytes_dl += nbytes

        tmp = sp.with_suffix(".tmp.npy")
        np.save(tmp, shard)
        tmp.replace(sp)
        elapsed = max(time.perf_counter() - t_var, 0.1)
        done_fr = i1
        rate = bytes_dl / 1e6 / elapsed
        eta_m = (elapsed / max(1, done_fr)) * (N_FRAMES - done_fr) / 60.0
        print(f"  [ARCO {short}] shard {si+1}/{n_shards} ({done_fr}/{N_FRAMES})  {rate:.2f} MB/s  ETA {eta_m:.1f}m", flush=True)

    # Assemble single mmap-friendly .npy file and prune shards
    full = np.empty((N_FRAMES, 180, 360), dtype=dt_store)
    for si in range(n_shards):
        i0 = si * shard_sz
        part = np.load(sdir / f"s{si:03d}.npy")
        full[i0 : i0 + part.shape[0]] = part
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


def main() -> None:
    ap = argparse.ArgumentParser(description="Fetch resumable 1962-1963 WB2 + single-level ARCO ERA5 data.")
    ap.add_argument("--out-dir", default=".build/replay/era5_1962_1963")
    ap.add_argument("--workers", type=int, default=16)
    ap.add_argument("--vars", default="all", help="Comma-separated subset of ARCO vars or 'all' or 'wb2'.")
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    fetch_wb2(out_dir)
    if args.vars == "wb2":
        return
    chosen = list(ARCO_VARS.keys()) if args.vars == "all" else [v.strip() for v in args.vars.split(",") if v.strip()]
    for vn in chosen:
        if vn not in ARCO_VARS:
            raise ValueError(f"Unknown ARCO var {vn!r}; choose from {list(ARCO_VARS)}")
        fetch_arco_var(out_dir, vn, ARCO_VARS[vn], workers=args.workers)
    print("ALL 1962-1963 downloads complete!", flush=True)


if __name__ == "__main__":
    main()
