"""Build visual inspection panels from the D3D11 ERA5 replay global atlas outputs."""
from __future__ import annotations

from pathlib import Path
import sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont

REPO = Path(__file__).resolve().parents[1]
DISTILL = REPO.parent / "ksp-volumetric-clouds-fcn3-distill"
OUT = REPO / ".build" / "replay"

for sub in ("src", "scripts", "runs/replay_deps"):
    p = str(DISTILL / sub)
    if p not in sys.path:
        sys.path.insert(0, p)


def _font(size: int) -> ImageFont.FreeTypeFont:
    return ImageFont.truetype("segoeui.ttf", size)


def load_rgba(path: Path, w: int, h: int) -> Image.Image:
    arr = np.fromfile(path, dtype=np.uint8).reshape(h, w, 4)[:, :, :3]
    return Image.fromarray(arr)


def make_global_comparison() -> None:
    """Compare GPU global atlas (720x360 and 360x180) vs ERA5 total cover & GridSat-B1 global IR."""
    import h5py
    from scipy.ndimage import map_coordinates

    atlas720 = load_rgba(OUT / "global_atlas_720.rgba", 2880, 1440)
    atlas720.save(OUT / "global_atlas_720.png", compress_level=3)
    has360 = (OUT / "global_atlas_360.rgba").exists()
    atlas360 = load_rgba(OUT / "global_atlas_360.rgba", 2880, 1440) if has360 else None
    if atlas360 is not None:
        atlas360.save(OUT / "global_atlas_360.png", compress_level=3)

    # Load real GridSat-B1 2017-09-08 00 UTC global IR for direct side-by-side comparison
    W, H = 1440, 720
    with h5py.File(DISTILL / "runs/morphology/data/gridsat.nc") as f:
        ch = f["irwin_cdr"]
        raw = ch[0]
        tb = raw.astype("f") * ch.attrs["scale_factor"] + ch.attrs["add_offset"]
        tb[raw == ch.attrs["_FillValue"]] = np.nan
        lats, lons = f["lat"][:], f["lon"][:]
    # Resample GridSat onto exact -180..+180, +90..-90 (H, W)
    lat_g = np.linspace(89.875, -89.875, H)
    lon_g = np.linspace(-179.875, 179.875, W)
    llon, llat = np.meshgrid(lon_g, lat_g)
    iy = (llat - lats[0]) / float(np.mean(np.diff(lats)))
    ix = (llon - lons[0]) / float(np.mean(np.diff(lons)))
    valid = (iy >= 0) & (iy <= len(lats) - 1)
    ir = np.full((H, W), np.nan, dtype=np.float32)
    ir[valid] = map_coordinates(np.nan_to_num(tb, nan=295.0), [iy[valid], ix[valid]], order=1, mode="nearest")
    ir_u8 = np.rint(np.clip((302.0 - np.nan_to_num(ir, nan=302.0)) / 110.0, 0.0, 1.0) * 255.0).astype(np.uint8)
    # Tint polar outside GridSat coverage (+-70 deg) dark slate
    ir_rgb = np.stack([ir_u8, ir_u8, ir_u8], axis=-1)
    ir_rgb[~valid] = [14, 24, 38]
    ir_img = Image.fromarray(ir_rgb)

    panels = [
        ("1. GPU D3D11 Global Atlas from 720x360 ASVR Snapshot (4.15 MB raw / 2.55 MiB zlib)", atlas720.resize((W, H), Image.LANCZOS)),
    ]
    if atlas360 is not None:
        panels.append(("2. GPU D3D11 Global Atlas from 360x180 ASVR Snapshot (1.04 MB raw / 748 KiB zlib)", atlas360.resize((W, H), Image.LANCZOS)))
    panels.append((f"{len(panels)+1}. Real Geostationary Satellite Reference: GridSat-B1 11 um IR (2017-09-08 00 UTC, +/-70 deg)", ir_img))

    pad = 40
    canvas = Image.new("RGB", (W, len(panels) * (H + pad) + 50), "#09131f")
    draw = ImageDraw.Draw(canvas)
    draw.text((16, 10), "ASVC D3D11 Global Cloud Atlas (2017-09-08 00 UTC)  vs  Real GridSat-B1 IR", font=_font(24), fill="#edf3ff")
    for idx, (label, img) in enumerate(panels):
        y = 50 + idx * (H + pad)
        draw.text((16, y + 8), label, font=_font(18), fill="#9bdafa")
        canvas.paste(img, (0, y + pad))
    canvas.save(OUT / "panel_global_comparison.png", compress_level=3)
    # Compact preview for fast visual inspection
    canvas.resize((1200, round(canvas.height * 1200 / canvas.width)), Image.LANCZOS).save(OUT / "panel_global_preview.png")
    print("Saved panel_global_comparison.png")


def make_showcase_panels() -> None:
    """Assemble 3-globe disk panel, 6-regime close orbital panel, and 4-view 3D flight panel."""
    # 1. Three full-globe 3D orbital disks
    disks = [
        ("Americas & Atlantic (Irma/Jose/Katia + Peru Sc)", "disk_americas_720.rgba"),
        ("Europe, Africa & S. Atlantic (Benguela/Atlantic/Canaries)", "disk_africa_720.rgba"),
        ("Pacific & Oceania (Southeast Open Cells/Trades/Tasman)", "disk_pacific_720.rgba"),
    ]
    S = 540
    c_disk = Image.new("RGB", (3 * S + 40, S + 90), "#09131f")
    d = ImageDraw.Draw(c_disk)
    d.text((16, 12), "Live D3D11 Orbit() Full-Globe Disks from Static 720x360 ASVR Snapshot", font=_font(22), fill="#edf3ff")
    for i, (lbl, fn) in enumerate(disks):
        im = load_rgba(OUT / fn, 1200, 1200).resize((S, S), Image.LANCZOS)
        x = 10 + i * (S + 10)
        d.text((x + 6, 52), lbl, font=_font(15), fill="#9bdafa")
        c_disk.paste(im, (x, 78))
    c_disk.save(OUT / "panel_disks.png", compress_level=3)

    # 2. Six 420 km close-up orbital views (3x2 grid)
    closes = [
        ("Hurricane Irma (Eye + Eyewall + Spirals)", "orbit_irma_720.rgba"),
        ("Peru (Closed-Cell Marine Sc Domes)", "orbit_peru_720.rgba"),
        ("South Atlantic (Closed-Cell Deck)", "orbit_atlantic_720.rgba"),
        ("Southeast Pacific (Marine Open Cells)", "orbit_southeast_720.rgba"),
        ("Atlantic Trades (Cumulus + Streets)", "orbit_trades_720.rgba"),
        ("Tasman Sea (Frontal Sheet + Cirrus)", "orbit_tasman_720.rgba"),
    ]
    C = 460
    c_close = Image.new("RGB", (3 * C + 40, 2 * (C + 36) + 60), "#09131f")
    d = ImageDraw.Draw(c_close)
    d.text((16, 12), "Live D3D11 Orbit() 420 km Regime Close-Ups (Single Global 720x360 ASVR Snapshot)", font=_font(22), fill="#edf3ff")
    for idx, (lbl, fn) in enumerate(closes):
        im = load_rgba(OUT / fn, 768, 768).resize((C, C), Image.LANCZOS)
        x = 10 + (idx % 3) * (C + 10)
        y = 54 + (idx // 3) * (C + 36)
        d.text((x + 6, y + 6), lbl, font=_font(16), fill="#9bdafa")
        c_close.paste(im, (x, y + 32))
    c_close.save(OUT / "panel_orbit_regimes.png", compress_level=3)

    # 3. Four 3D volumetric flight views (2x2 grid)
    flights = [
        ("Flight 13 km: Hurricane Irma Eyewall (Stage 1 LightVol)", "flight_irma_720.rgba"),
        ("Flight 3.4 km: Peruvian Stratocumulus Deck", "flight_peru_720.rgba"),
        ("Flight 2.6 km: Southeast Marine Open Cells", "flight_southeast_720.rgba"),
        ("Flight 250 m: Cape Canaveral Pad Looking Up", "flight_cape_720.rgba"),
    ]
    FW, FH = 640, 360
    c_flt = Image.new("RGB", (2 * FW + 30, 2 * (FH + 36) + 60), "#09131f")
    d = ImageDraw.Draw(c_flt)
    d.text((16, 12), "Live D3D11 3D Volumetric Flight (March + 128^3 LightVol) from Same Global ASVR Snapshot", font=_font(22), fill="#edf3ff")
    for idx, (lbl, fn) in enumerate(flights):
        im = load_rgba(OUT / fn, 1280, 720).resize((FW, FH), Image.LANCZOS)
        x = 10 + (idx % 2) * (FW + 10)
        y = 54 + (idx // 2) * (FH + 36)
        d.text((x + 6, y + 6), lbl, font=_font(16), fill="#9bdafa")
        c_flt.paste(im, (x, y + 32))
    c_flt.save(OUT / "panel_flight_views.png", compress_level=3)
    print("Saved panel_disks.png, panel_orbit_regimes.png, panel_flight_views.png")


if __name__ == "__main__":
    make_global_comparison()
    make_showcase_panels()
