"""Verify and label the 1440p --semantics replay captures."""
import argparse
from pathlib import Path

import numpy as np
from PIL import Image
from scipy.ndimage import minimum_filter

from panels import panel


def check(folder):
    def read(name):
        pixels = np.memmap(folder / (name + ".rgba"), mode="r", dtype=np.uint8)
        return pixels.reshape(1440, 2560, 4)[:, :, :3]

    globe, orbit, local, normal = map(read, ("globe", "map", "local", "normal"))
    # A depth-free nadir view of the same region must show the same
    # geographic column in scaled and local coordinates, at both divisors.
    assert np.array_equal(orbit, local), "Map and flight semantic projections differ"
    assert not np.array_equal(normal, local), "Overlay persisted after disabling it"
    assert np.ptp(globe[:32, :32], axis=(0, 1)).max() == 0, "Overlay leaked off the globe"
    for channel in range(3):
        assert np.ptp(globe[:, :, channel]) > 100, "Missing cloud layer"
    # The annual Cape fixture has a clear patch. Ignore 40 px at its
    # boundary to allow for cloud height and off-axis parallax. On the
    # blue background a positive red excess detects even faint clouds.
    clear = (orbit <= orbit.min((0, 1)) + 1).all(axis=2)
    interior = minimum_filter(clear, size=81, mode="constant")
    assert interior.sum() > 1000, "No clear interior in the annual Cape fixture"
    for name in ("map_normal", "normal"):
        assert read(name)[:, :, 0][interior].max() <= 17, f"Cloud in clear column of {name}"
    print(f"Checked {interior.sum()} interior pixels in each view.")
    rows = []
    for label, frames in [("Globe", (globe, read("globe_normal"))),
                          ("Map\n149.81 km", (orbit, read("map_normal"))),
                          ("Flight\n149.81 km", (local, normal))]:
        cells = [np.asarray(Image.fromarray(a).resize((560, 315), Image.Resampling.LANCZOS))
                 for a in frames]
        rows.append((label, cells))
    panel(folder.parent / "semantics.png", "Cloud semantics   /   Cape Canaveral",
          "Red = low, green = middle, blue = ice. Mixed colours show overlap. Dark terrain indicates clear sky.",
          ["Layer support  /  overlay on", "Clouds  /  overlay off"], rows)
    print("Matched full-resolution map and flight overlays. All three channels present.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    check(parser.parse_args().folder)
