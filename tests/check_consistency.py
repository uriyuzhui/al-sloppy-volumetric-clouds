"""Evaluate zoom, rotation and time-warp consistency captures from render.exe --consistency."""
from pathlib import Path
import sys

sys.path.insert(0, '.build/deps')
import numpy as np
from scipy.ndimage import gaussian_filter, map_coordinates

CASES = ['zoom_near', 'zoom_mid', 'zoom_high', 'fov_zoom', 'fov_high',
         'rotate_yaw', 'rotate_pitch', 'warp_fast']
REFS = [0, 8, 12, 16, 23]
LUMA = np.array([.21, .72, .07], dtype='f')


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
    for name in CASES:
        live_p = capture / f'cons_{name}.rgba'
        ref_p = capture / f'cons_{name}_ref.rgba'
        if not live_p.exists() or not ref_p.exists():
            continue
        live = np.memmap(live_p, np.uint8, 'r', shape=(24, 720, 1280, 4))[:, :, :, :3].astype('f')
        ref = np.memmap(ref_p, np.uint8, 'r', shape=(5, 720, 1280, 4))[:, :, :, :3].astype('f')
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
        else:
            extra = f'ref_p99s={[round(s[1],1) for s in ref_stats]}'

        print(f'{name:13s} | {mae:10.2f} {p99:6.1f} {blotch:7.2f} {ecorr:6.3f} | {step_mae:9.2f} {step_p99:8.1f} | {extra}')

        if sheet_dir:
            # Contact sheet: 3 poses (0, 12, 23): [live, 160-step ref, 6x |live - ref|]
            rows = []
            for ri in (0, 2, 4):
                a = live[REFS[ri]][::2, ::2].astype(np.uint8)
                b = ref[ri][::2, ::2].astype(np.uint8)
                d = np.clip(np.abs(live[REFS[ri]] - ref[ri]) * 6, 0, 255).astype(np.uint8)[::2, ::2]
                rows.append(np.concatenate([a, b, d], axis=1))
            Image.fromarray(np.concatenate(rows, axis=0)).save(sheet_dir / f'{name}.png')


if __name__ == '__main__':
    cap = sys.argv[1] if len(sys.argv) > 1 else '.build'
    sheets = sys.argv[2] if len(sys.argv) > 2 else None
    inspect_dir(cap, sheets)
