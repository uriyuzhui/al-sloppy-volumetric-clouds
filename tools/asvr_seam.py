"""Exact 3D Ishikawa spatiotemporal graph-cut seam solver for periodic ERA5 replay loops.

Finds a monotonic cut-time surface T(lat, lon) inside the multi-week annual overlap
between Branch A (tail of year 2, e.g. 1963-06-21..07-21) and Branch B (pre-roll of
year 1, e.g. 1962-06-21..07-21) using scipy.sparse.csgraph.maximum_flow.

Each pixel transitions smoothly from Branch A -> Branch B over a short local window
2*W centered on T(lat, lon), avoiding global 5-day contrast-dulling dissolves while
routing spatial transition corridors through quiet, well-matched regions.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import math
from pathlib import Path
import sys
import time

import numpy as np

REPO = Path(__file__).resolve().parents[1]
_DEPS = REPO / ".build" / "deps"
if _DEPS.is_dir():
    sys.path.insert(0, str(_DEPS))


def _smootherstep(x: np.ndarray) -> np.ndarray:
    u = np.clip(x, 0.0, 1.0)
    return (u * u * u * (u * (u * 6.0 - 15.0) + 10.0)).astype(np.float32)


def _blend_occ(a: np.ndarray, b: np.ndarray, alpha: np.ndarray) -> np.ndarray:
    """Log-odds + linear hybrid occupancy blend matching asvc.hlsl blendOccupancy()."""
    ac = np.clip(a, 0.004, 0.996)
    bc = np.clip(b, 0.004, 0.996)
    la = np.log(ac / (1.0 - ac))
    lb = np.log(bc / (1.0 - bc))
    lo = 1.0 / (1.0 + np.exp(-((1.0 - alpha) * la + alpha * lb)))
    lin = (1.0 - alpha) * a + alpha * b
    return np.clip(0.45 * lin + 0.55 * lo, 0.0, 1.0).astype(np.float32)


def _resize_wrap(arr: np.ndarray, w: int, h: int) -> np.ndarray:
    import cv2
    ah, aw = arr.shape[:2]
    pad = max(1, min(4, aw // 8))
    ext = np.concatenate([arr[:, -pad:], arr, arr[:, :pad]], axis=1)
    interp = cv2.INTER_AREA if (w < aw and h < ah) else cv2.INTER_LINEAR
    ext_w = int(round(w * (aw + 2 * pad) / aw))
    up = cv2.resize(ext.astype(np.float32), (ext_w, h), interpolation=interp)
    sx = int(round(w * pad / aw))
    return up[:, sx : sx + w].astype(np.float32)


def _gauss_wrap(arr: np.ndarray, sigma: float) -> np.ndarray:
    import cv2
    pad = max(2, int(math.ceil(sigma * 3.0)))
    ext = np.concatenate([arr[:, -pad:], arr, arr[:, :pad]], axis=1)
    sm = cv2.GaussianBlur(ext.astype(np.float32), (0, 0), sigma, borderType=cv2.BORDER_REPLICATE)
    return sm[:, pad:-pad].astype(np.float32)


def _find_cover_file(era_dir: Path, short: str) -> Path:
    matches = sorted(era_dir.glob(f"arco_{short}_*.npy"))
    if not matches:
        raise FileNotFoundError(
            f"Missing arco_{short}_*.npy in {era_dir}; run tools/fetch_era5_year.py first"
        )
    return matches[0]


def _load_overlap_from_era(era_dir: Path, start_a: dt.datetime, n_loop: int,
                           n_ov: int, w: int, h: int) -> tuple[np.ndarray, np.ndarray, list[str]]:
    """Load Branch A (tail) & Branch B (pre-roll) from arco_{lcc,mcc,hcc}_*.npy arrays."""
    import cv2
    arrs = [np.load(_find_cover_file(era_dir, s), mmap_mode="r") for s in ("lcc", "mcc", "hcc")]
    expected_min = n_loop + n_ov
    for s, arr in zip(("lcc", "mcc", "hcc"), arrs):
        if arr.shape[0] < expected_min:
            raise ValueError(f"arco_{s} has {arr.shape[0]} frames, need at least {expected_min}")

    def _to_f32_slice(arr: np.ndarray, idx: int) -> np.ndarray:
        frame = arr[idx]
        f = frame.astype(np.float32) / 255.0 if arr.dtype == np.uint8 else frame.astype(np.float32)
        if f.shape != (h, w):
            f = cv2.resize(f, (w, h), interpolation=cv2.INTER_AREA)
        return f

    a_list, b_list, stamps = [], [], []
    for i in range(n_ov):
        a_list.append(np.stack([_to_f32_slice(arr, n_loop + i) for arr in arrs]))
        b_list.append(np.stack([_to_f32_slice(arr, i) for arr in arrs]))
        stamps.append((start_a + dt.timedelta(hours=6 * i)).strftime("%Y-%m-%dT%H"))
    return np.stack(a_list), np.stack(b_list), stamps


def _load_overlap_pair(cover_dir: Path, start_a: dt.datetime, start_b: dt.datetime,
                       n_frames: int, w: int, h: int) -> tuple[np.ndarray, np.ndarray, list[str]]:
    """Load Branch A (tail) & Branch B (pre-roll) cloud layers (n, 3, h, w) rolled -180..+180."""
    import cv2
    a_list, b_list, stamps = [], [], []
    for i in range(n_frames):
        ta = start_a + dt.timedelta(hours=6 * i)
        tb = start_b + dt.timedelta(hours=6 * i)
        fa = cover_dir / f"{ta.strftime('%Y-%m-%dT%H')}.npy"
        fb = cover_dir / f"{tb.strftime('%Y-%m-%dT%H')}.npy"
        if not fa.exists() or not fb.exists():
            raise FileNotFoundError(f"Missing overlap frame: {fa.exists()=} {fb.exists()=} ({ta}, {tb})")
        ca = np.load(fa)[:3, :720, :]  # drop total & duplicate south pole
        cb = np.load(fb)[:3, :720, :]
        ca = np.roll(ca, 720, axis=2)  # 0..360 -> -180..+180
        cb = np.roll(cb, 720, axis=2)
        a_list.append(np.stack([cv2.resize(ca[c].astype(np.float32) / 255.0, (w, h), interpolation=cv2.INTER_AREA) for c in range(3)]))
        b_list.append(np.stack([cv2.resize(cb[c].astype(np.float32) / 255.0, (w, h), interpolation=cv2.INTER_AREA) for c in range(3)]))
        stamps.append(ta.strftime("%Y-%m-%dT%H"))
    return np.stack(a_list), np.stack(b_list), stamps


def solve_ishikawa_seam(
    data_cost: np.ndarray,
    edge_weight: np.ndarray,
    lam: float,
    scale: float = 1000.0,
) -> np.ndarray:
    """Exact 3D Ishikawa s-t min-cut assigning each (y, x) an optimal label k in [0..K-1].

    Args:
        data_cost: (K, H, W) float non-negative unary cost of placing the cut at level k.
        edge_weight: (K, H, W) float spatial mismatch modulation (higher -> discourage cutting across).
        lam: spatial smoothness weight.
        scale: integer quantization scale for scipy maximum_flow.
    Returns:
        labels: (H, W) int32 array in [0..K-1].
    """
    from scipy.sparse import csr_matrix
    from scipy.sparse.csgraph import maximum_flow

    K, H, W = data_cost.shape
    N = H * W
    SRC = K * N
    SNK = SRC + 1
    total_nodes = SNK + 1

    # Integer capacities safely below int64 max
    dc_i = np.maximum(1, np.rint(data_cost * scale).astype(np.int64))
    INF = int(max(dc_i.sum() // max(1, K) * 4, 1_000_000_000))
    INF = min(INF, 10**12)

    rows_l, cols_l, caps_l = [], [], []

    def add_edges(u: np.ndarray, v: np.ndarray, c: np.ndarray) -> None:
        rows_l.append(u.astype(np.int32))
        cols_l.append(v.astype(np.int32))
        caps_l.append(c.astype(np.int64))

    pix = np.arange(N, dtype=np.int32)
    # 1. Source -> level 0 (INF)
    add_edges(np.full(N, SRC, np.int32), pix, np.full(N, INF, np.int64))

    # 2. Forward temporal edges n(k, p) -> n(k+1, p) with data cost; backward INF for monotonicity
    for k in range(K - 1):
        u = k * N + pix
        v = (k + 1) * N + pix
        add_edges(u, v, dc_i[k].ravel())
        add_edges(v, u, np.full(N, INF, np.int64))
    # Last level -> Sink
    add_edges((K - 1) * N + pix, np.full(N, SNK, np.int32), dc_i[K - 1].ravel())

    # 3. Spatial 4-neighbor smoothness edges (periodic horizontally)
    lat_1d = 90.0 - (np.arange(H, dtype=np.float32) + 0.5) * (180.0 / H)
    cos_lat = np.maximum(0.08, np.cos(np.deg2rad(lat_1d)))[:, None]
    yy, xx = np.meshgrid(np.arange(H, dtype=np.int32), np.arange(W, dtype=np.int32), indexing="ij")
    p_all = (yy * W + xx).ravel()
    p_right = (yy * W + ((xx + 1) % W)).ravel()
    p_down = (yy[:-1] * W + xx[:-1]).ravel()
    p_down_n = ((yy[:-1] + 1) * W + xx[:-1]).ravel()
    cos_r = np.broadcast_to(cos_lat, (H, W)).ravel()
    cos_d = (0.5 * (cos_lat[:-1] + cos_lat[1:]) * np.ones((1, W), np.float32)).ravel()

    for k in range(K):
        ew = edge_weight[k]
        # Horizontal periodic edges
        wr = 0.5 * (ew + np.roll(ew, -1, axis=1)).ravel()
        cr = np.maximum(1, np.rint(lam * cos_r * wr * scale).astype(np.int64))
        u_r = k * N + p_all
        v_r = k * N + p_right
        add_edges(u_r, v_r, cr)
        add_edges(v_r, u_r, cr)
        # Vertical edges
        wd = 0.5 * (ew[:-1] + ew[1:]).ravel()
        cd = np.maximum(1, np.rint(lam * cos_d * wd * scale).astype(np.int64))
        u_d = k * N + p_down
        v_d = k * N + p_down_n
        add_edges(u_d, v_d, cd)
        add_edges(v_d, u_d, cd)

    rows = np.concatenate(rows_l)
    cols = np.concatenate(cols_l)
    caps = np.concatenate(caps_l)
    graph = csr_matrix((caps, (rows, cols)), shape=(total_nodes, total_nodes))

    res = maximum_flow(graph, SRC, SNK)
    # Recover source-side reachable nodes in residual graph G_f = graph - res.flow
    from scipy.sparse.csgraph import breadth_first_order
    # Keep only edges with strictly positive residual capacity
    resid = graph - res.flow
    resid.eliminate_zeros()
    resid.data = (resid.data > 0).astype(np.int8)
    resid.eliminate_zeros()
    reachable = breadth_first_order(resid, SRC, directed=True, return_predecessors=False)
    in_S = np.zeros(total_nodes, dtype=bool)
    in_S[reachable] = True
    # Because of backward INF edges, in_S[:K*N] is a prefix for each pixel; cut label = sum(in_S) - 1
    in_S_grid = in_S[: K * N].reshape(K, H, W)
    labels = np.clip(in_S_grid.sum(axis=0) - 1, 0, K - 1).astype(np.int32)
    return labels


def _alpha_volume(T_steps: np.ndarray, n_frames: int, half_w: float) -> np.ndarray:
    """Compute (n_frames, H, W) smootherstep blend weight: 0 = Branch A (tail), 1 = Branch B (pre-roll)."""
    t = np.arange(n_frames, dtype=np.float32)[:, None, None]
    return _smootherstep((t - T_steps[None, :, :] + half_w) / max(1e-4, 2.0 * half_w))


def _dis_flow_blend(a: np.ndarray, b: np.ndarray, alpha: np.ndarray) -> np.ndarray:
    """Local cycle-consistent DIS optical flow warp strictly inside active transition pixels."""
    import cv2
    out = a.copy()
    active = (alpha > 0.01) & (alpha < 0.99)
    if not active.any():
        return np.where(alpha >= 0.99, b, a).astype(np.float32)
    h, w = alpha.shape
    gx, gy = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    pad = w // 8
    dis = cv2.DISOpticalFlow_create(cv2.DISOPTICAL_FLOW_PRESET_FAST)
    for c in range(3):
        au = np.rint(np.clip(a[c], 0, 1) * 255).astype(np.uint8)
        bu = np.rint(np.clip(b[c], 0, 1) * 255).astype(np.uint8)
        ap = np.pad(au, ((0, 0), (pad, pad)), mode="wrap")
        bp = np.pad(bu, ((0, 0), (pad, pad)), mode="wrap")
        fab = dis.calc(ap, bp, None)[:, pad:-pad].astype(np.float32)
        fba = dis.calc(bp, ap, None)[:, pad:-pad].astype(np.float32)
        # Forward-backward cycle consistency gate
        rx = np.mod(gx + fab[..., 0], float(w))
        ry = np.clip(gy + fab[..., 1], 0.0, h - 1.0)
        fbar = cv2.remap(fba, rx, ry, cv2.INTER_LINEAR, borderMode=cv2.BORDER_WRAP)
        cyc = np.hypot(fab[..., 0] + fbar[..., 0], fab[..., 1] + fbar[..., 1])
        trust = np.clip(1.0 - (cyc - 0.8) / 2.5, 0.0, 1.0) * 0.85
        fab = np.clip(fab, -6.0, 6.0) * trust[..., None]
        fba = np.clip(fba, -6.0, 6.0) * trust[..., None]
        mxa = np.mod(gx - alpha * fab[..., 0], float(w))
        mya = np.clip(gy - alpha * fab[..., 1], 0.0, h - 1.0)
        mxb = np.mod(gx - (1.0 - alpha) * fba[..., 0], float(w))
        myb = np.clip(gy - (1.0 - alpha) * fba[..., 1], 0.0, h - 1.0)
        wa = cv2.remap(a[c], mxa, mya, cv2.INTER_LINEAR, borderMode=cv2.BORDER_WRAP)
        wb = cv2.remap(b[c], mxb, myb, cv2.INTER_LINEAR, borderMode=cv2.BORDER_WRAP)
        out[c] = _blend_occ(wa, wb, alpha)
    return out


def _evaluate_seam(
    name: str,
    branch_a: np.ndarray,
    branch_b: np.ndarray,
    alpha: np.ndarray,
    mode: str,
    cos_w: np.ndarray,
    real_step_mae: float,
    real_grad_mean: float,
) -> tuple[dict, np.ndarray]:
    """Compute contrast dip, ghosting mismatch, 6h step jump, spatial seam grad ratio, & worst hotspot."""
    n, _, h, w = branch_a.shape
    blended = np.empty_like(branch_a)
    for t in range(n):
        al = alpha[t]
        if al.max() <= 1e-5:
            blended[t] = branch_a[t]
        elif al.min() >= 1.0 - 1e-5:
            blended[t] = branch_b[t]
        elif mode == "linear":
            blended[t] = (1.0 - al[None]) * branch_a[t] + al[None] * branch_b[t]
        elif mode == "logodds":
            blended[t] = _blend_occ(branch_a[t], branch_b[t], al[None])
        elif mode == "flow":
            blended[t] = _dis_flow_blend(branch_a[t], branch_b[t], al)
        else:
            raise ValueError(mode)

    # Contrast ratio vs real branch A/B linear reference
    c_ratios = []
    for t in range(n):
        al_m = float(np.average(alpha[t], weights=cos_w))
        wm = np.sqrt(float(np.average((blended[t] - np.average(blended[t], weights=np.broadcast_to(cos_w[None], (3, h, w)))) ** 2,
                                      weights=np.broadcast_to(cos_w[None], (3, h, w)))))
        sa = math.sqrt(float(np.average((branch_a[t] - np.average(branch_a[t], weights=np.broadcast_to(cos_w[None], (3, h, w)))) ** 2,
                                        weights=np.broadcast_to(cos_w[None], (3, h, w)))))
        sb = math.sqrt(float(np.average((branch_b[t] - np.average(branch_b[t], weights=np.broadcast_to(cos_w[None], (3, h, w)))) ** 2,
                                        weights=np.broadcast_to(cos_w[None], (3, h, w)))))
        s_ref = (1.0 - al_m) * sa + al_m * sb
        c_ratios.append(wm / max(s_ref, 1e-5))
    max_dip_pct = (1.0 - min(c_ratios)) * 100.0
    int_dip_days = float(np.sum(np.maximum(0.0, 1.0 - np.array(c_ratios))) * 0.25)

    # Ghosting exposure: weighted |A - B| at exact transition pixels (weight = 4 * a * (1 - a))
    lw = np.array([0.45, 0.30, 0.25], np.float32)[None, :, None, None]
    ab_diff = np.sum(np.abs(branch_a - branch_b) * lw, axis=1)  # (n, h, w)
    tw = 4.0 * alpha * (1.0 - alpha)
    tw_w = tw * cos_w[None]
    tw_sum = float(tw_w.sum())
    if tw_sum > 1e-6:
        ghost_mean = float((ab_diff * tw_w).sum() / tw_sum)
        active_vals = ab_diff[tw > 0.25]
        ghost_p99 = float(np.percentile(active_vals, 99)) if active_vals.size else 0.0
    else:
        ghost_mean = float(np.average(ab_diff[-1], weights=cos_w))
        ghost_p99 = float(np.percentile(ab_diff[-1], 99))

    # 6h temporal step jump
    steps = [float(np.average(np.abs(blended[t] - blended[t - 1]), weights=np.broadcast_to(cos_w[None], (3, h, w))))
             for t in range(1, n)]
    max_step = max(steps)
    mean_step = sum(steps) / len(steps)

    # Spatial seam gradient ratio inside transition corridors (0.05 < a < 0.95)
    g_vals = []
    for t in range(n):
        m = (alpha[t] > 0.05) & (alpha[t] < 0.95)
        if m.any():
            dx = np.roll(blended[t], -1, axis=2) - np.roll(blended[t], 1, axis=2)
            dy = np.gradient(blended[t], axis=1)
            gm = np.hypot(0.5 * dx, dy).mean(axis=0)
            g_vals.append(float(gm[m].mean()))
    seam_grad_ratio = (sum(g_vals) / len(g_vals)) / max(real_grad_mean, 1e-6) if g_vals else 1.0

    # Worst 15x15 deg regional ghosting hotspot (max over t, lat, lon)
    import cv2
    gh_map = ab_diff * (tw if tw_sum > 1e-6 else np.zeros_like(tw))
    if tw_sum <= 1e-6:
        gh_map[-1] = ab_diff[-1]
    box_px = max(3, int(round(15.0 * w / 360.0)))
    best_sc, best_t, best_y, best_x = -1.0, 0, h // 2, w // 2
    for t in range(n):
        if gh_map[t].max() <= 1e-5:
            continue
        pad = box_px
        ext = np.concatenate([gh_map[t, :, -pad:], gh_map[t], gh_map[t, :, :pad]], axis=1)
        sm = cv2.blur(ext, (box_px, box_px), borderType=cv2.BORDER_REPLICATE)[:, pad:-pad]
        # Avoid extreme poles (>72 deg)
        sm[: h // 10, :] = 0.0
        sm[-h // 10 :, :] = 0.0
        idx = int(np.argmax(sm))
        iy, ix = divmod(idx, w)
        if sm[iy, ix] > best_sc:
            best_sc = float(sm[iy, ix])
            best_t, best_y, best_x = t, iy, ix
    lon_hot = round(-180.0 + (best_x + 0.5) * 360.0 / w, 1)
    lat_hot = round(90.0 - (best_y + 0.5) * 180.0 / h, 1)

    metrics = dict(
        name=name,
        mode=mode,
        max_contrast_dip_pct=round(max_dip_pct, 2),
        integrated_dip_days=round(int_dip_days, 3),
        ghost_mean_mismatch=round(ghost_mean, 4),
        ghost_p99_mismatch=round(ghost_p99, 4),
        mean_6h_step=round(mean_step, 4),
        max_6h_step=round(max_step, 4),
        max_step_vs_real=round(max_step / max(real_step_mae, 1e-6), 2),
        seam_grad_vs_real=round(seam_grad_ratio, 3),
        worst_hotspot=dict(t_idx=int(best_t), lat=lat_hot, lon=lon_hot, score=round(best_sc, 4)),
        contrast_curve=[round(x, 4) for x in c_ratios],
    )
    return metrics, blended


def main() -> None:
    ap = argparse.ArgumentParser(description="Solve & benchmark 3D Ishikawa spatiotemporal annual cloud seam.")
    ap.add_argument("--era-dir", default=str(REPO / ".build/replay/era5_1962_1963"),
                    help="Directory produced by tools/fetch_era5_year.py (contains metadata.json and arco_{lcc,mcc,hcc}_*.npy).")
    ap.add_argument("--cover-dir", default=None,
                    help="Optional fallback directory of per-timestamp YYYY-MM-DDTHH.npy cloud-cover frames.")
    ap.add_argument("--start", default=None, help="UTC pre-roll start YYYY-MM-DDTHH (defaults to metadata.json).")
    ap.add_argument("--loop-days", type=int, default=None, help="Periodic loop length in days (defaults to metadata.json or 365).")
    ap.add_argument("--overlap-days", type=int, default=None, help="Overlap window length in days (defaults to metadata.json or 30).")
    ap.add_argument("--out-dir", default=str(REPO / ".build/runs/seam"))
    ap.add_argument("--out", default=None, help="Output seam .npz path (default: <out-dir>/seam.npz).")
    ap.add_argument("--solve-w", type=int, default=90)
    ap.add_argument("--solve-h", type=int, default=45)
    ap.add_argument("--eval-w", type=int, default=360)
    ap.add_argument("--eval-h", type=int, default=180)
    ap.add_argument("--k-steps", type=int, default=25)
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    seam_out = Path(args.out) if args.out else (out_dir / "seam.npz")
    era_dir = Path(args.era_dir)

    meta = {}
    meta_path = era_dir / "metadata.json"
    if meta_path.exists():
        meta = json.loads(meta_path.read_text(encoding="utf-8"))

    start_str = args.start or meta.get("start") or "1962-06-21T18"
    loop_days = args.loop_days if args.loop_days is not None else int(meta.get("loop_days", 365))
    overlap_days = args.overlap_days if args.overlap_days is not None else int(meta.get("overlap_days", 30))
    n_loop = loop_days * 4
    n_frames = overlap_days * 4 + 1
    start_b = dt.datetime.strptime(start_str, "%Y-%m-%dT%H")
    start_a = start_b + dt.timedelta(hours=6 * n_loop)

    print(f"Loading {n_frames}-frame {overlap_days}-day overlap ({start_a} vs {start_b})...", flush=True)
    t0 = time.perf_counter()
    if args.cover_dir:
        a_hi, b_hi, stamps = _load_overlap_pair(Path(args.cover_dir), start_a, start_b, n_frames, args.eval_w, args.eval_h)
    else:
        a_hi, b_hi, stamps = _load_overlap_from_era(era_dir, start_a, n_loop, n_frames, args.eval_w, args.eval_h)
    print(f"Loaded shape {a_hi.shape} in {time.perf_counter() - t0:.1f}s", flush=True)

    # Downsample to coarse solve grid
    sw, sh = args.solve_w, args.solve_h
    a_lo = np.stack([np.stack([_resize_wrap(a_hi[t, c], sw, sh) for c in range(3)]) for t in range(n_frames)])
    b_lo = np.stack([np.stack([_resize_wrap(b_hi[t, c], sw, sh) for c in range(3)]) for t in range(n_frames)])

    lw = np.array([0.45, 0.30, 0.25], np.float32)[None, :, None, None]
    diff_lo = np.sum(np.abs(a_lo - b_lo) * lw, axis=1)  # (n, sh, sw)
    act_lo = np.sum(np.maximum(a_lo, b_lo) * lw, axis=1)

    lat_hi = 90.0 - (np.arange(args.eval_h, dtype=np.float32) + 0.5) * (180.0 / args.eval_h)
    cos_hi = np.broadcast_to(np.maximum(0.05, np.cos(np.deg2rad(lat_hi)))[:, None], (args.eval_h, args.eval_w)).astype(np.float32)
    lat_lo = 90.0 - (np.arange(sh, dtype=np.float32) + 0.5) * (180.0 / sh)
    cos_lo = np.broadcast_to(np.maximum(0.08, np.cos(np.deg2rad(lat_lo)))[:, None], (sh, sw)).astype(np.float32)

    # Real ERA5 baselines
    real_step_mae = float(np.mean([
        np.average(np.abs(a_hi[t] - a_hi[t - 1]), weights=np.broadcast_to(cos_hi[None], (3, args.eval_h, args.eval_w)))
        for t in range(1, n_frames)
    ]))
    real_grad_mean = float(np.mean([
        np.hypot(0.5 * (np.roll(a_hi[t], -1, axis=2) - np.roll(a_hi[t], 1, axis=2)),
                 np.gradient(a_hi[t], axis=1)).mean()
        for t in range(0, n_frames, max(1, min(4, n_frames)))
    ]))
    print(f"Real ERA5 baselines: mean 6h step={real_step_mae:.4f}, mean grad={real_grad_mean:.4f}", flush=True)

    # Candidate cut times inside the overlap window (scales cleanly for short test runs)
    margin = min(12, max(1, n_frames // 10))
    if n_frames <= 2 * margin + 1:
        margin = 0
    k_eff = min(args.k_steps, max(2, n_frames - 2 * margin))
    cand_t = np.linspace(float(margin), float(n_frames - 1 - margin), k_eff, dtype=np.float32)

    # Baseline 1: Hard cut at end of overlap window
    alpha_hard = np.zeros((n_frames, args.eval_h, args.eval_w), np.float32)
    alpha_hard[-1] = 1.0
    m_hard, _ = _evaluate_seam("hard_cut", a_hi, b_hi, alpha_hard, "linear", cos_hi, real_step_mae, real_grad_mean)

    # Baseline 2: Global smootherstep dissolve (5-day dissolve for 30-day overlap)
    t_arr = np.arange(n_frames, dtype=np.float32)[:, None, None]
    g5_len = min(20.0, max(1.0, float(n_frames - 1) * 0.25))
    alpha_g5 = np.broadcast_to(_smootherstep((t_arr - (n_frames - 1 - g5_len)) / g5_len), (n_frames, args.eval_h, args.eval_w)).copy()
    m_g5, _ = _evaluate_seam("global_5d", a_hi, b_hi, alpha_g5, "linear", cos_hi, real_step_mae, real_grad_mean)

    print(f"\n{'Method':24s} | {'MaxDip%':>7s} | {'IntDipD':>7s} | {'GhMean':>6s} | {'GhP99':>6s} | {'MaxStp':>6s} | {'GradR':>5s} | {'Solve':>5s}")
    for m in (m_hard, m_g5):
        print(f"{m['name']:24s} | {m['max_contrast_dip_pct']:6.2f}% | {m['integrated_dip_days']:7.3f} | "
              f"{m['ghost_mean_mismatch']:6.4f} | {m['ghost_p99_mismatch']:6.4f} | "
              f"{m['max_step_vs_real']:5.2f}x | {m['seam_grad_vs_real']:5.3f} |     -")

    # Sweep (2W hours, lambda)
    sweep = []
    best_entry = None
    best_T_hi = None
    best_W = 3.0
    best_lam = 1.5
    for win_h, lam in [(24, 0.08), (24, 0.15), (24, 0.30), (24, 0.50), (36, 0.15), (36, 0.30), (36, 0.50), (48, 0.30), (48, 0.50)]:
        half_w = (win_h / 6.0) * 0.5  # in 6h steps
        # Compute window-averaged unary data cost for each candidate cut time
        dc = np.zeros((k_eff, sh, sw), np.float32)
        ew = np.zeros((k_eff, sh, sw), np.float32)
        for k, tk in enumerate(cand_t):
            w_t = np.maximum(0.0, 1.0 - np.abs(np.arange(n_frames, dtype=np.float32) - tk) / max(1.0, half_w + 0.5))
            w_t /= max(w_t.sum(), 1e-6)
            m_win = (diff_lo * w_t[:, None, None]).sum(axis=0)
            a_win = (act_lo * w_t[:, None, None]).sum(axis=0)
            dc[k] = (m_win + 0.08 * a_win) * cos_lo
            ew[k] = 0.25 + 0.75 * m_win
        ts = time.perf_counter()
        labels = solve_ishikawa_seam(dc, ew, lam=lam)
        dt_solve = time.perf_counter() - ts
        T_lo = cand_t[labels]
        # Smoothly upsample cut surface (periodic wrap)
        T_lo_sm = _gauss_wrap(T_lo, sigma=1.2)
        T_hi = _gauss_wrap(_resize_wrap(T_lo_sm, args.eval_w, args.eval_h), sigma=2.5)
        alpha = _alpha_volume(T_hi, n_frames, half_w)
        tag = f"gc_w{win_h}h_l{lam}"
        m_lin, _ = _evaluate_seam(tag, a_hi, b_hi, alpha, "linear", cos_hi, real_step_mae, real_grad_mean)
        m_lin["solve_s"] = round(dt_solve, 2)
        m_lin["win_h"] = win_h
        m_lin["lam"] = lam
        m_lin["cut_day_min"] = round(float(T_hi.min()) * 0.25, 1)
        m_lin["cut_day_max"] = round(float(T_hi.max()) * 0.25, 1)
        sweep.append(m_lin)
        print(f"{tag:24s} | {m_lin['max_contrast_dip_pct']:6.2f}% | {m_lin['integrated_dip_days']:7.3f} | "
              f"{m_lin['ghost_mean_mismatch']:6.4f} | {m_lin['ghost_p99_mismatch']:6.4f} | "
              f"{m_lin['max_step_vs_real']:5.2f}x | {m_lin['seam_grad_vs_real']:5.3f} | {dt_solve:4.1f}s")
        # Composite score balancing ghosting, contrast dip, step jump, and spatial smoothness
        score = (m_lin["ghost_mean_mismatch"] * 10.0
                 + m_lin["max_contrast_dip_pct"] * 0.08
                 + max(0.0, m_lin["max_step_vs_real"] - 1.15) * 2.0
                 + max(0.0, m_lin["seam_grad_vs_real"] - 1.03) * 15.0)
        m_lin["composite_score"] = round(score, 4)
        if best_entry is None or score < best_entry["composite_score"]:
            best_entry = m_lin
            best_T_hi = T_hi.copy()
            best_W = half_w
            best_lam = lam

    # Evaluate log-odds & flow blends on the winning graph-cut surface
    assert best_T_hi is not None
    alpha_best = _alpha_volume(best_T_hi, n_frames, best_W)
    m_gc_lo, _ = _evaluate_seam(f"{best_entry['name']}_logodds", a_hi, b_hi, alpha_best, "logodds", cos_hi, real_step_mae, real_grad_mean)
    m_gc_fl, _ = _evaluate_seam(f"{best_entry['name']}_flow", a_hi, b_hi, alpha_best, "flow", cos_hi, real_step_mae, real_grad_mean)
    for m in (m_gc_lo, m_gc_fl):
        print(f"{m['name']:24s} | {m['max_contrast_dip_pct']:6.2f}% | {m['integrated_dip_days']:7.3f} | "
              f"{m['ghost_mean_mismatch']:6.4f} | {m['ghost_p99_mismatch']:6.4f} | "
              f"{m['max_step_vs_real']:5.2f}x | {m['seam_grad_vs_real']:5.3f} |     -")

    # Pick winning blend mode between linear / logodds / flow
    best_mode_m = min([best_entry, m_gc_lo, m_gc_fl],
                      key=lambda m: m["ghost_mean_mismatch"] * 10.0 + m["max_contrast_dip_pct"] * 0.12 + max(0.0, m["max_step_vs_real"] - 1.15) * 2.0)

    # Save winning seam surface + full metrics
    seam_out.parent.mkdir(parents=True, exist_ok=True)
    np.savez_compressed(
        seam_out,
        T_steps=best_T_hi.astype(np.float32),
        W_steps=np.float32(best_W),
        lam=np.float32(best_lam),
        best_mode=best_mode_m["mode"],
        start_a=start_a.strftime("%Y-%m-%dT%H"),
        start_b=start_b.strftime("%Y-%m-%dT%H"),
        n_frames=np.int32(n_frames),
        loop_days=np.int32(loop_days),
        overlap_days=np.int32(overlap_days),
        hotspot_g5_json=json.dumps(m_g5["worst_hotspot"]),
        hotspot_gc_json=json.dumps(best_mode_m["worst_hotspot"]),
    )
    all_metrics = {
        "real_baselines": {"mean_6h_step": round(real_step_mae, 4), "mean_grad": round(real_grad_mean, 4)},
        "hard_cut": m_hard,
        "global_5d": m_g5,
        "sweep": sweep,
        "best_linear": best_entry,
        "best_logodds": m_gc_lo,
        "best_flow": m_gc_fl,
        "winner": best_mode_m,
        "stamps": stamps,
    }
    (out_dir / "seam_metrics.json").write_text(json.dumps(all_metrics, indent=2), encoding="utf-8")
    print(f"\nWinner: {best_mode_m['name']} | MaxDip={best_mode_m['max_contrast_dip_pct']}% (vs g5 {m_g5['max_contrast_dip_pct']}%) | "
          f"GhMean={best_mode_m['ghost_mean_mismatch']} (vs g5 {m_g5['ghost_mean_mismatch']}) | "
          f"Hotspot GC={best_mode_m['worst_hotspot']} | Hotspot g5={m_g5['worst_hotspot']}")
    print(f"Saved {seam_out} and {out_dir / 'seam_metrics.json'}")


if __name__ == "__main__":
    main()
