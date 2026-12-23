"""Evaluate zoom, rotation and time-warp consistency captures from render.exe --consistency."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import binary_erosion, gaussian_filter, map_coordinates

CASES32 = ['zoom_near', 'zoom_mid', 'zoom_high', 'fov_zoom', 'fov_high',
           'rotate_yaw', 'rotate_pitch', 'warp_fast', 'zoom_ceil', 'zoom_far',
           'shadow_dolly', 'shadow_lowsun', 'shadow_pan']
CASES = CASES32
# Regression caps anchored to the r3 candidate run (V9 + E2 sub-sampling).
GATES32 = {
    'zoom_near': dict(lag_mae=0.55, lag_p99=4.8, step_w=0.05, step_p99=0.5, floor2=1.25),
    'zoom_mid': dict(lag_mae=1.85, lag_p99=20.0, step_w=1.75, step_p99=20.5, floor2=2.50),
    'zoom_high': dict(lag_mae=2.00, lag_p99=22.5, step_w=1.55, step_p99=20.5, floor2=2.65),
    'fov_zoom': dict(lag_mae=1.70, lag_p99=10.0, step_w=0.36, step_p99=2.9, floor2=1.90),
    'fov_high': dict(lag_mae=1.50, lag_p99=21.0, step_w=0.92, step_p99=10.4, floor2=2.40),
    'rotate_yaw': dict(lag_mae=0.80, lag_p99=4.0, step_w=0.20, step_p99=2.0, floor2=1.55),
    'rotate_pitch': dict(lag_mae=0.80, lag_p99=7.5, step_w=0.20, step_p99=2.2, floor2=1.30),
    'warp_fast': dict(lag_mae=1.25, lag_p99=9.5, step_w=2.10, step_p99=3.2, floor2=1.95),
    'zoom_ceil': dict(lag_mae=2.05, lag_p99=18.5, step_w=3.25, step_p99=30.5, floor2=3.00),
    'zoom_far': dict(lag_mae=3.90, lag_p99=33.5, step_w=1.85, step_p99=17.5, floor2=4.30),
    'shadow_dolly': dict(lag_mae=1.05, lag_p99=16.5, step_w=0.25, step_p99=2.2, floor2=1.65),
    'shadow_lowsun': dict(lag_mae=0.55, lag_p99=11.0, step_w=0.12, step_p99=1.4, floor2=2.15),
    'shadow_pan': dict(lag_mae=3.95, lag_p99=23.5, step_w=0.15, step_p99=2.5, floor2=2.45),
}
GATES = {
    'zoom_near': dict(mae=1.25, p99=13.0),
    'zoom_mid': dict(mae=2.70, p99=32.0),
    'zoom_high': dict(mae=2.80, p99=26.0),
    'fov_zoom': dict(mae=2.40, p99=15.0),
    'fov_high': dict(mae=2.95, p99=27.0),
    'rotate_yaw': dict(mae=1.35, p99=9.5),
    'rotate_pitch': dict(mae=1.20, p99=13.0),
    'warp_fast': dict(mae=2.15, p99=15.0),
    'zoom_ceil': dict(mae=3.10, p99=26.0),
    'zoom_far': dict(mae=4.35, p99=43.0),
    'shadow_dolly': dict(mae=1.55, p99=15.0),
    'shadow_lowsun': dict(mae=1.90, p99=20.0),
    'shadow_pan': dict(mae=4.70, p99=26.0),
}


def gate(tag, found, gates):
    """Return False and list the first offenders when a metric exceeds its cap."""
    fails = []
    for name, limits in gates.items():
        for key, cap in limits.items():
            value = found.get(name, {}).get(key)
            if value is not None and value > cap:
                fails.append(f'{name}.{key}={value:.2f}>{cap}')
    if fails:
        print(f'FAIL [{tag}] ' + '; '.join(fails))
        return False
    print(f'PASS [{tag}]')
    return True
REFS = [0, 8, 12, 16, 23]
LUMA = np.array([.21, .72, .07], dtype='f')


def ocean_mask(img, erode=4):
    """Identify clear-ocean pixels (lit or cloud-shadowed) without foreground clouds."""
    # Clear sky/ocean backdrop is (.16, .31, .45)*255 = (40.8, 79.1, 114.8).
    # Ground shadows darken all channels proportionally, keeping B > 2.1*R and R < 45.
    m = (img[:, :, 2] > img[:, :, 0] * 2.15) & (img[:, :, 0] < 45.0) & (img[:, :, 2] > 20.0)
    return binary_erosion(m, iterations=erode) if erode > 0 else m


def warp_sphere_pose(img, R, eye0, yaw0, pitch0, eye1, yaw1, pitch1, shell_alt=0.0):
    """Exact spherical reprojection of frame-1 pixels onto sphere (R + shell_alt) into frame 0."""
    h, w = img.shape[:2]
    cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
    yy, xx = np.meshgrid(np.arange(h, dtype='f') - cy, np.arange(w, dtype='f') - cx, indexing='ij')
    ndc_x = xx / 1280.0
    ndc_y = -yy / 720.0

    def basis(yaw, pitch):
        c, s, cy_, sy = np.cos(pitch), np.sin(pitch), np.cos(yaw), np.sin(yaw)
        r = np.array([0.96 * cy_, 0.0, -0.96 * sy], dtype='f')
        u = np.array([-0.54 * s * sy, 0.54 * c, -0.54 * s * cy_], dtype='f')
        f = np.array([c * sy, s, c * cy_], dtype='f')
        return r, u, f

    r0, u0, f0 = basis(yaw0, pitch0)
    r1, u1, f1 = basis(yaw1, pitch1)
    dx = f1[0] + ndc_x * r1[0] + ndc_y * u1[0]
    dy = f1[1] + ndc_x * r1[1] + ndc_y * u1[1]
    dz = f1[2] + ndc_x * r1[2] + ndc_y * u1[2]
    inv = 1.0 / np.sqrt(dx * dx + dy * dy + dz * dz)
    dx *= inv; dy *= inv; dz *= inv
    rad = R + shell_alt
    along = -(eye1[0] * dx + eye1[1] * dy + eye1[2] * dz)
    mx = eye1[0] + dx * along; my = eye1[1] + dy * along; mz = eye1[2] + dz * along
    # Cancellation-free (rad - rMid)*(rad + rMid)
    r_mid = np.sqrt(mx * mx + my * my + mz * mz)
    disc = (rad - r_mid) * (rad + r_mid)
    hit = disc > 0
    t = along - np.sqrt(np.maximum(disc, 0.0))
    hit &= t > 100.0
    vx = (eye1[0] - eye0[0]) + dx * t
    vy = (eye1[1] - eye0[1]) + dy * t
    vz = (eye1[2] - eye0[2]) + dz * t
    pf = vx * f0[0] + vy * f0[1] + vz * f0[2]
    pr = (vx * r0[0] + vy * r0[1] + vz * r0[2]) / np.dot(r0, r0)
    pu = (vx * u0[0] + vy * u0[1] + vz * u0[2]) / np.dot(u0, u0)
    sx = cx + 1280.0 * (pr / np.maximum(pf, 1e-6))
    sy = cy - 720.0 * (pu / np.maximum(pf, 1e-6))
    mask = hit & (pf > 0.1) & (sy >= 2) & (sy <= h - 3) & (sx >= 2) & (sx <= w - 3)
    out = np.empty_like(img, dtype='f')
    for ch in range(3):
        out[:, :, ch] = map_coordinates(img[:, :, ch], [sy, sx], order=1, mode='nearest')
    return out, mask


def warp_sphere_dolly(img, alt0, pitch, dolly0, dolly1, cloud_alt=3200.0, R=6371000.0):
    """Project frame-1 pixels onto sphere (R + cloud_alt) and reproject into frame 0."""
    c, s = np.cos(pitch), np.sin(pitch)
    f = np.array([0.0, s, c], dtype='f')
    eye0 = np.array([0.0, R + alt0, 0.0], dtype='f') - f * dolly0
    eye1 = np.array([0.0, R + alt0, 0.0], dtype='f') - f * dolly1
    return warp_sphere_pose(img, R, eye0, 0.0, pitch, eye1, 0.0, pitch, cloud_alt)


def edge_strength(img):
    g = gaussian_filter(img @ LUMA, 1.0)
    gx, gy = np.gradient(g)
    return float(np.percentile(np.hypot(gx, gy), 99))


def inspect_fast32(capture):
    capture = Path(capture)
    print(f'{"case":12s} | {"lag_mae":>7s} {"lag_p99":>7s} | {"step_w":>6s} {"step99":>6s} | {"long_w":>6s} {"long99":>6s} | {"std":>5s} {"edge":>5s} | {"extra":s}')
    found = {}
    for name in CASES32:
        live_p = capture / f'cons_{name}.rgba'
        set_p = capture / f'cons_{name}_set32.rgba'
        if not live_p.exists() or not set_p.exists():
            continue
        live = np.memmap(live_p, np.uint8, 'r', shape=(24, 720, 1280, 4))[:, :, :, :3].astype('f')
        nset = 3 if name == 'zoom_near' else 2
        s32 = np.memmap(set_p, np.uint8, 'r', shape=(nset, 720, 1280, 4))[:, :, :, :3].astype('f')
        ref2_p = capture / f'cons_{name}_ref2.rgba'
        ref2 = (np.memmap(ref2_p, np.uint8, 'r', shape=(5, 720, 1280, 4))[:, :, :, :3].astype('f')
                if ref2_p.exists() else None)
        # Temporal lag: live[12] vs settled 32-step at identical pose t=12
        dlag = np.abs(live[12] - s32[1])
        lag_mae = float(dlag.mean())
        lag_p99 = float(np.percentile(dlag.max(axis=2), 99))
        # Cold vs settled 32-step jitter/convergence gap at t=12
        dcold = np.abs(s32[0] - s32[1])
        cold_mae = float(dcold.mean())
        std12 = float((live[12] @ LUMA).std())
        edge12 = edge_strength(live[12])
        step_w = step_p99 = long_w = long_p99 = 0.0
        extra = f'cold_vs_set={cold_mae:.2f}'
        floor2 = None
        if ref2 is not None:
            d2 = np.abs(s32[1] - ref2[2])
            floor2 = (float(d2.mean()), float(np.percentile(d2.max(2), 99)))
            extra += f' floor2={floor2[0]:.2f}/{floor2[1]:.1f}'
        extra += f' edge={edge_strength(live[12]):.1f}/{edge_strength(s32[1]):.1f}/' + (
            f'{edge_strength(ref2[2]):.1f}' if ref2 is not None else '0.0')
        if name == 'zoom_mid' and ref2 is not None:
            band = np.abs(live[12] - ref2[2])[200:330]
            band2 = np.abs(s32[1] - ref2[2])[200:330]
            extra += f' band={band.mean():.2f}/{band2.mean():.2f}'

        if name in ('fov_zoom', 'fov_high', 'zoom_far'):
            span = 0.55 if name == 'fov_zoom' else 0.60
            scales = [1.0 - span * (t / 12.0 if t <= 12 else (24 - t) / 12.0) for t in range(24)]
            ws, wp = [], []
            for k in range(23):
                pred, m = warp_fov(live[k], scales[k], scales[k + 1])
                d = np.abs(live[k + 1] - pred)
                ws.append(d[m].mean()); wp.append(np.percentile(d.max(2)[m], 99))
            step_w, step_p99 = float(np.mean(ws)), float(np.mean(wp))
            ratio = scales[0] / scales[12]
            blur = np.stack([gaussian_filter(live[12, :, :, c], 0.45 * ratio) for c in range(3)], axis=2)
            pred, m = warp_fov(blur, scales[12], scales[0])
            dl = np.abs(live[0] - pred)
            long_w, long_p99 = float(dl[m].mean()), float(np.percentile(dl.max(2)[m], 99))
            # Also check settled t12 -> settled t0 (pure spatial FOV invariance, zero temporal lag!)
            blur_s = np.stack([gaussian_filter(s32[1, :, :, c], 0.45 * ratio) for c in range(3)], axis=2)
            pred_s, ms = warp_fov(blur_s, scales[12], scales[0])
            ds = np.abs(live[0] - pred_s)
            extra += f' set_fov={ds[ms].mean():.2f}/{np.percentile(ds.max(2)[ms],99):.1f}'
        elif name in ('rotate_yaw', 'rotate_pitch'):
            def ang(t):
                return (1.5 * np.pi / 180.0 * t, -0.08) if name == 'rotate_yaw' else (0.0, -0.25 + (0.40 / 24.0) * t)
            ws, wp = [], []
            for k in range(23):
                y0, p0 = ang(k); y1, p1 = ang(k + 1)
                pred, m = warp_rotate(live[k], y0, p0, y1, p1)
                d = np.abs(live[k + 1] - pred)
                ws.append(d[m].mean()); wp.append(np.percentile(d.max(2)[m], 99))
            step_w, step_p99 = float(np.mean(ws)), float(np.mean(wp))
            y0, p0 = ang(0); y1, p1 = ang(12)
            pred, m = warp_rotate(live[0], y0, p0, y1, p1)
            dl = np.abs(live[12] - pred)
            long_w, long_p99 = float(dl[m].mean()), float(np.percentile(dl.max(2)[m], 99))
        elif name in ('zoom_mid', 'zoom_high', 'zoom_ceil'):
            cfg = {
                'zoom_mid':  (7400.0, -0.14, 250.0, 3200.0),
                'zoom_high': (35000.0, -0.47, 2000.0, 3400.0),
                'zoom_ceil': (8500.0, -0.36, 1400.0, 3200.0),
            }[name]
            alt0, pitch, step_d, calt = cfg
            ws, wp = [], []
            for k in range(23):
                pred, m = warp_sphere_dolly(live[k], alt0, pitch, step_d * k, step_d * (k + 1), calt)
                d = np.abs(live[k + 1] - pred)
                if m.any():
                    ws.append(d[m].mean()); wp.append(np.percentile(d.max(2)[m], 99))
            step_w, step_p99 = float(np.mean(ws)), float(np.mean(wp))
            # 4-frame dolly warp around midpoint (t=8 -> t=12)
            pred, m = warp_sphere_dolly(live[8], alt0, pitch, step_d * 8, step_d * 12, calt)
            dl = np.abs(live[12] - pred)
            long_w, long_p99 = float(dl[m].mean()), float(np.percentile(dl.max(2)[m], 99))
            # Frame-to-frame max jump spike (catches ceiling/LOD crossings!)
            extra += f' max_step={max(ws):.2f}@{int(np.argmax(ws))}'
        elif name == 'zoom_near':
            # Check horizontal seam (max row second difference inside lower cloud rows 400..620)
            seams = []
            for img in (live[0], live[12], s32[0], s32[1]):
                rows = (img[400:620] @ LUMA).mean(axis=1)
                seams.append(float(np.abs(np.diff(rows, n=2)).max()))
            # Hitchcock dolly pair: live[0] (settled wide at d=0) vs s32[2] (settled narrowed at d=1200)
            # Compare central 320x240 cloud patch mean/std/edge + pixel MAE
            c0 = live[0][240:480, 480:800]
            c1 = s32[2][240:480, 480:800]
            dd = np.abs(c0 - c1)
            long_w, long_p99 = float(dd.mean()), float(np.percentile(dd.max(2), 99))
            extra += f' seam(t0/t12/c12/s12)={[round(x,2) for x in seams]} hitch_mean={(c0@LUMA).mean():.1f}->{(c1@LUMA).mean():.1f}'
        elif name == 'warp_fast':
            stds = [float((live[k] @ LUMA).std()) for k in range(24)]
            jumps = [float(np.abs(live[k + 1] - live[k]).mean()) for k in range(23)]
            step_w, step_p99 = float(np.mean(jumps)), float(np.max(jumps))
            extra += f' std={min(stds):.1f}..{max(stds):.1f}'
        elif name == 'shadow_dolly':
            # Exact ground-sphere (r = R, zero parallax!) reprojection on pure ocean-shadow pixels!
            ws, wp = [], []
            for k in range(23):
                pred, m = warp_sphere_dolly(live[k], 5000.0, -0.65, 2400.0 * k, 2400.0 * (k + 1), 0.0, R=600000.0)
                om = m & ocean_mask(live[k + 1], 4) & ocean_mask(pred, 4)
                if om.sum() > 200:
                    d = np.abs(live[k + 1] - pred)
                    ws.append(d[om].mean()); wp.append(np.percentile(d.max(2)[om], 99))
            step_w, step_p99 = (float(np.mean(ws)), float(np.mean(wp))) if ws else (0.0, 0.0)
            # Long ground warp: t=0 (5 km, full sunMap) -> t=12 (22 km) and t=0 -> t=23 (38 km, direct shadowAt)
            pred12, m12 = warp_sphere_dolly(live[0], 5000.0, -0.65, 0.0, 2400.0 * 12, 0.0, R=600000.0)
            om12 = m12 & ocean_mask(live[12], 4) & ocean_mask(pred12, 4)
            dl12 = np.abs(live[12] - pred12)
            pred23, m23 = warp_sphere_dolly(live[0], 5000.0, -0.65, 0.0, 2400.0 * 23, 0.0, R=600000.0)
            om23 = m23 & ocean_mask(live[23], 4) & ocean_mask(pred23, 4)
            dl23 = np.abs(live[23] - pred23)
            long_w = float(dl23[om23].mean()) if om23.sum() > 200 else 0.0
            long_p99 = float(np.percentile(dl23.max(2)[om23], 99)) if om23.sum() > 200 else 0.0
            om_lag = ocean_mask(s32[1], 4)
            shd_lag = float(dlag[om_lag].mean()) if om_lag.any() else 0.0
            # Shadow depth (mean ocean B drop from clear 114.8) at t=0, 12, 23
            drops = [float(114.8 - live[tk][:, :, 2][ocean_mask(live[tk], 4)].mean())
                     if ocean_mask(live[tk], 4).any() else 0.0 for tk in (0, 12, 23)]
            extra += f' shd_lag={shd_lag:.2f} shd_0->12={dl12[om12].mean() if om12.sum()>200 else 0:.2f} drops={[round(x,1) for x in drops]}'
        elif name == 'shadow_lowsun':
            scales = [1.0 - 0.60 * (t / 12.0 if t <= 12 else (24 - t) / 12.0) for t in range(24)]
            ws, wp = [], []
            for k in range(23):
                pred, m = warp_fov(live[k], scales[k], scales[k + 1])
                om = m & ocean_mask(live[k + 1], 4) & ocean_mask(pred, 4)
                if om.sum() > 200:
                    d = np.abs(live[k + 1] - pred)
                    ws.append(d[om].mean()); wp.append(np.percentile(d.max(2)[om], 99))
            step_w, step_p99 = (float(np.mean(ws)), float(np.mean(wp))) if ws else (0.0, 0.0)
            ratio = scales[0] / scales[12]
            blur = np.stack([gaussian_filter(live[12, :, :, c], 0.45 * ratio) for c in range(3)], axis=2)
            pred, m = warp_fov(blur, scales[12], scales[0])
            om = m & ocean_mask(live[0], 4) & ocean_mask(pred, 4)
            dl = np.abs(live[0] - pred)
            long_w = float(dl[om].mean()) if om.sum() > 200 else 0.0
            long_p99 = float(np.percentile(dl.max(2)[om], 99)) if om.sum() > 200 else 0.0
            # Measure ocean shadow banding gradient p99 at magnified t=12!
            om12 = ocean_mask(live[12], 6)
            gx, gy = np.gradient(live[12, :, :, 2])
            g99 = float(np.percentile(np.hypot(gx, gy)[om12], 99)) if om12.any() else 0.0
            shd_lag = float(dlag[om12].mean()) if om12.any() else 0.0
            shd_std = float(live[12, :, :, 2][om12].std()) if om12.any() else 0.0
            extra += f' shd_lag={shd_lag:.2f} shd_grad99={g99:.2f} shd_std={shd_std:.2f}'
        elif name == 'shadow_pan':
            # Exact ground-sphere warp across horizontal flight + yaw!
            R = 6371000.0
            ws, wp = [], []
            for k in range(23):
                e0 = np.array([75.0 * k, R + 5500.0, 0.0], dtype='f')
                e1 = np.array([75.0 * (k + 1), R + 5500.0, 0.0], dtype='f')
                y0, y1 = 0.5 * np.pi / 180.0 * k, 0.5 * np.pi / 180.0 * (k + 1)
                pred, m = warp_sphere_pose(live[k], R, e0, y0, -0.42, e1, y1, -0.42, 0.0)
                om = m & ocean_mask(live[k + 1], 4) & ocean_mask(pred, 4)
                if om.sum() > 200:
                    d = np.abs(live[k + 1] - pred)
                    ws.append(d[om].mean()); wp.append(np.percentile(d.max(2)[om], 99))
            step_w, step_p99 = (float(np.mean(ws)), float(np.mean(wp))) if ws else (0.0, 0.0)
            e0 = np.array([0.0, R + 5500.0, 0.0], dtype='f')
            e12 = np.array([75.0 * 12, R + 5500.0, 0.0], dtype='f')
            pred, m = warp_sphere_pose(live[0], R, e0, 0.0, -0.42, e12, 6.0 * np.pi / 180.0, -0.42, 0.0)
            om = m & ocean_mask(live[12], 4) & ocean_mask(pred, 4)
            dl = np.abs(live[12] - pred)
            long_w = float(dl[om].mean()) if om.sum() > 200 else 0.0
            long_p99 = float(np.percentile(dl.max(2)[om], 99)) if om.sum() > 200 else 0.0
            om_lag = ocean_mask(s32[1], 4)
            shd_lag = float(dlag[om_lag].mean()) if om_lag.any() else 0.0
            extra += f' shd_lag={shd_lag:.2f} shd_max_step={max(ws) if ws else 0:.2f}@{int(np.argmax(ws)) if ws else 0}'

        print(f'{name:13s} | {lag_mae:7.2f} {lag_p99:7.1f} | {step_w:6.2f} {step_p99:6.1f} | {long_w:6.2f} {long_p99:6.1f} | {std12:5.1f} {edge12:5.1f} | {extra}')
        found[name] = dict(lag_mae=lag_mae, lag_p99=lag_p99, step_w=step_w, step_p99=step_p99,
                           floor2=floor2[0] if floor2 else 0.0)
    return gate('fast32', found, GATES32)


def warp_fov(img, src_scale, dst_scale):
    """Project dst crop pixels back into src crop under a pure FOV scale about screen center."""
    h, w = img.shape[:2]
    # Center crop is [640..1920) x [360..1080) of 2560x1440 -> center is (639.5, 359.5).
    cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
    yy, xx = np.meshgrid(np.arange(h, dtype='f') - cy, np.arange(w, dtype='f') - cx, indexing='ij')
    ratio = dst_scale / src_scale
    sy = cy + yy * ratio
    sx = cx + xx * ratio
    mask = (sy >= 2) & (sy <= h - 3) & (sx >= 2) & (sx <= w - 3)
    out = np.empty_like(img, dtype='f')
    for c in range(img.shape[2]):
        out[:, :, c] = map_coordinates(img[:, :, c].astype('f'), [sy, sx], order=1, mode='nearest')
    return out, mask


def warp_rotate(img, yaw0, pitch0, yaw1, pitch1):
    """Exact spherical homography projecting frame 1 crop pixels into frame 0."""
    h, w = img.shape[:2]
    cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
    yy, xx = np.meshgrid(np.arange(h, dtype='f') - cy, np.arange(w, dtype='f') - cx, indexing='ij')
    # Crop is [640..1920) x [360..1080) of 2560x1440 -> NDC in full frame is xx/1280, -yy/720.
    ndc_x = xx / 1280.0
    ndc_y = -yy / 720.0

    def basis(yaw, pitch):
        c, s, cy_, sy = np.cos(pitch), np.sin(pitch), np.cos(yaw), np.sin(yaw)
        right = np.array([0.96 * cy_, 0.0, -0.96 * sy], dtype='f')
        up = np.array([-0.54 * s * sy, 0.54 * c, -0.54 * s * cy_], dtype='f')
        fwd = np.array([c * sy, s, c * cy_], dtype='f')
        return right, up, fwd

    r1, u1, f1 = basis(yaw1, pitch1)
    r0, u0, f0 = basis(yaw0, pitch0)
    # World ray direction in frame 1 (unnormalized is fine for projective division)
    dx = f1[0] + ndc_x * r1[0] + ndc_y * u1[0]
    dy = f1[1] + ndc_x * r1[1] + ndc_y * u1[1]
    dz = f1[2] + ndc_x * r1[2] + ndc_y * u1[2]
    # Project onto frame 0 basis
    pf = dx * f0[0] + dy * f0[1] + dz * f0[2]
    pr = (dx * r0[0] + dy * r0[1] + dz * r0[2]) / np.dot(r0, r0)
    pu = (dx * u0[0] + dy * u0[1] + dz * u0[2]) / np.dot(u0, u0)
    sx = cx + 1280.0 * (pr / np.maximum(pf, 1e-6))
    sy = cy - 720.0 * (pu / np.maximum(pf, 1e-6))
    mask = (pf > 0.1) & (sy >= 2) & (sy <= h - 3) & (sx >= 2) & (sx <= w - 3)
    out = np.empty_like(img, dtype='f')
    for c in range(img.shape[2]):
        out[:, :, c] = map_coordinates(img[:, :, c].astype('f'), [sy, sx], order=1, mode='nearest')
    return out, mask


def metrics(live, truth):
    diff = np.abs(live - truth)
    mae = float(diff.mean())
    p99 = float(np.percentile(diff.max(axis=2), 99))
    dl = (live @ LUMA) - (truth @ LUMA)
    blotch = float(np.abs(gaussian_filter(dl, 1.5)).mean())
    lx, ly = np.gradient(gaussian_filter(live @ LUMA, 1.0))
    tx, ty = np.gradient(gaussian_filter(truth @ LUMA, 1.0))
    g_l = np.hypot(lx, ly).ravel()
    g_t = np.hypot(tx, ty).ravel()
    ecorr = float(np.corrcoef(g_l, g_t)[0, 1]) if g_t.std() > 1e-4 and g_l.std() > 1e-4 else 1.0
    return mae, p99, blotch, ecorr


def inspect_dir(capture, sheet_dir=None):
    capture = Path(capture)
    if sheet_dir:
        from PIL import Image
        sheet_dir = Path(sheet_dir)
        sheet_dir.mkdir(parents=True, exist_ok=True)
    print(f'{"case":13s} | {"vs_ref_mae":>10s} {"p99":>6s} {"blotch":>7s} {"ecorr":>6s} | {"step_warp":>9s} {"warp_p99":>8s} | {"extra":s}')
    found = {}
    for name in CASES:
        live_p = capture / f'cons_{name}.rgba'
        ref_p = capture / f'cons_{name}_ref.rgba'
        if not live_p.exists() or not ref_p.exists():
            continue
        live = np.memmap(live_p, np.uint8, 'r', shape=(24, 720, 1280, 4))[:, :, :, :3].astype('f')
        ref = np.memmap(ref_p, np.uint8, 'r', shape=(5, 720, 1280, 4))[:, :, :, :3].astype('f')
        ref2_p = capture / f'cons_{name}_ref2.rgba'
        ref2 = (np.memmap(ref2_p, np.uint8, 'r', shape=(5, 720, 1280, 4))[:, :, :, :3].astype('f')
                if ref2_p.exists() else None)
        ref_stats = [metrics(live[REFS[i]], ref[i]) for i in range(5)]
        mae = np.mean([s[0] for s in ref_stats])
        p99 = np.mean([s[1] for s in ref_stats])
        blotch = np.mean([s[2] for s in ref_stats])
        ecorr = np.mean([s[3] for s in ref_stats])

        step_mae, step_p99, extra = 0.0, 0.0, ''
        if name in ('fov_zoom', 'fov_high'):
            span = 0.55 if name == 'fov_zoom' else 0.60
            scales = [1.0 - span * (t / 12.0 if t <= 12 else (24 - t) / 12.0) for t in range(24)]
            w_maes, w_p99s = [], []
            for k in range(23):
                pred, mask = warp_fov(live[k], scales[k], scales[k + 1])
                d = np.abs(live[k + 1] - pred)
                w_maes.append(d[mask].mean())
                w_p99s.append(np.percentile(d.max(axis=2)[mask], 99))
            step_mae, step_p99 = float(np.mean(w_maes)), float(np.mean(w_p99s))
            # Check narrow->wide invariance (downsampled to matched resolution)
            # on BOTH live and 160-step ref so resolution loss isn't conflated with shape drift.
            ratio = scales[0] / scales[12]
            blur_r = np.stack([gaussian_filter(ref[2, :, :, c], 0.45 * ratio) for c in range(3)], axis=2)
            pred_r, m_r = warp_fov(blur_r, scales[12], scales[0])
            dr = np.abs(ref[0] - pred_r)
            blur_l = np.stack([gaussian_filter(live[12, :, :, c], 0.45 * ratio) for c in range(3)], axis=2)
            pred_l, m_l = warp_fov(blur_l, scales[12], scales[0])
            dl = np.abs(live[0] - pred_l)
            extra = f'narrow->wide ref={dr[m_r].mean():.2f}/{np.percentile(dr.max(2)[m_r],99):.1f} live={dl[m_l].mean():.2f}/{np.percentile(dl.max(2)[m_l],99):.1f}'
        elif name in ('rotate_yaw', 'rotate_pitch'):
            def pose_angles(t):
                if name == 'rotate_yaw':
                    return 1.5 * np.pi / 180.0 * t, -0.08
                return 0.0, -0.25 + (0.40 / 24.0) * t
            w_maes, w_p99s = [], []
            for k in range(23):
                y0, p0 = pose_angles(k)
                y1, p1 = pose_angles(k + 1)
                pred, mask = warp_rotate(live[k], y0, p0, y1, p1)
                d = np.abs(live[k + 1] - pred)
                w_maes.append(d[mask].mean())
                w_p99s.append(np.percentile(d.max(axis=2)[mask], 99))
            step_mae, step_p99 = float(np.mean(w_maes)), float(np.mean(w_p99s))
            # Also check 160-step ref rotation invariance across 8 frames
            y0, p0 = pose_angles(REFS[0])
            y1, p1 = pose_angles(REFS[1])
            pred_r, m_r = warp_rotate(ref[0], y0, p0, y1, p1)
            dr = np.abs(ref[1] - pred_r)
            extra = f'ref_8f_warp={dr[m_r].mean():.2f}/{np.percentile(dr.max(2)[m_r],99):.1f}'
        elif name == 'warp_fast':
            # Frame-to-frame contrast stability & max frame jump
            stds = [float((live[k] @ LUMA).std()) for k in range(24)]
            ref_stds = [float((ref[i] @ LUMA).std()) for i in range(5)]
            jumps = [float(np.abs(live[k + 1] - live[k]).mean()) for k in range(23)]
            step_mae = float(np.mean(jumps))
            step_p99 = float(np.max(jumps))
            extra = f'std={min(stds):.1f}..{max(stds):.1f} (ref {min(ref_stds):.1f}..{max(ref_stds):.1f}) ref_maes={[round(s[0],2) for s in ref_stats]}'
        elif name in ('shadow_dolly', 'shadow_lowsun', 'shadow_pan'):
            shd_maes, shd_p99s = [], []
            for ri in range(5):
                om = ocean_mask(ref[ri], 4)
                if om.sum() > 200:
                    dd = np.abs(live[REFS[ri]] - ref[ri])
                    shd_maes.append(float(dd[om].mean()))
                    shd_p99s.append(float(np.percentile(dd.max(2)[om], 99)))
            om12 = ocean_mask(live[12], 6)
            gx, gy = np.gradient(live[12, :, :, 2])
            g99 = float(np.percentile(np.hypot(gx, gy)[om12], 99)) if om12.any() else 0.0
            extra = f'shd_vs_ref={np.mean(shd_maes) if shd_maes else 0:.2f}/{np.mean(shd_p99s) if shd_p99s else 0:.1f} shd_grad99={g99:.2f} ref_p99s={[round(s[1],1) for s in ref_stats]}'
        else:
            extra = f'ref_p99s={[round(s[1],1) for s in ref_stats]}'

        if ref2 is not None:
            stats2 = [metrics(live[REFS[i]], ref2[i]) for i in range(5)]
            extra += f' vs_ref2={np.mean([q[0] for q in stats2]):.2f}/{np.mean([q[1] for q in stats2]):.1f}'
        if name == 'zoom_mid':
            band = [np.abs(live[REFS[i]] - ref[i])[200:330].mean() for i in range(5)]
            extra += f' band={np.mean(band):.2f}'
        extra += f' edge={edge_strength(live[12]):.1f}/{edge_strength(ref[2]):.1f}/' + (
            f'{edge_strength(ref2[2]):.1f}' if ref2 is not None else '0.0')
        print(f'{name:13s} | {mae:10.2f} {p99:6.1f} {blotch:7.2f} {ecorr:6.3f} | {step_mae:9.2f} {step_p99:8.1f} | {extra}')
        found[name] = dict(mae=mae, p99=p99)

        if sheet_dir:
            # Contact sheet: 3 poses (0, 12, 23): [live, 160-step ref, 6x |live - ref|]
            rows = []
            for ri in (0, 2, 4):
                a = live[REFS[ri]][::2, ::2].astype(np.uint8)
                b = ref[ri][::2, ::2].astype(np.uint8)
                d = np.clip(np.abs(live[REFS[ri]] - ref[ri]) * 6, 0, 255).astype(np.uint8)[::2, ::2]
                rows.append(np.concatenate([a, b, d], axis=1))
            Image.fromarray(np.concatenate(rows, axis=0)).save(sheet_dir / f'{name}.png')
    return gate('consistency', found, GATES)


if __name__ == '__main__':
    if '--fast32' in sys.argv:
        args = [a for a in sys.argv[1:] if a != '--fast32']
        ok = inspect_fast32(args[0] if args else '.build')
    else:
        cap = sys.argv[1] if len(sys.argv) > 1 else '.build'
        sheets = sys.argv[2] if len(sys.argv) > 2 else None
        ok = inspect_dir(cap, sheets)
    sys.exit(0 if ok else 1)
