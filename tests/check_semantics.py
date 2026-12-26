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
    # Check the actual palette on the harness's uniform blue background.
    # All five classes should occur, in increasing order of visible cloud.
    palette = np.array([[44, 60, 82], [73, 158, 218], [54, 210, 167],
                        [213, 172, 61], [212, 215, 220]], dtype=np.int16)
    labels = np.full(orbit.shape[:2], -1, dtype=np.int8)
    for index, color in enumerate(palette):
        labels[(np.abs(orbit - color) <= 1).all(axis=2)] = index
    assert labels.min() >= 0, "Unknown cover colour"
    assert np.bincount(labels.ravel(), minlength=5).min() > 1000, "Missing cover class"
    clear = labels == 0
    # The old support overlay marked the bay low-cloud even when both
    # images were clear. Check the Cape itself and a patch west of it.
    assert clear[720, 1280], "Cape centre is not marked clear"
    assert clear[610:830, 950:1280].mean() > .65, "Missing Cape clearing"
    # Ignore 40 px around boundaries for parallax from layer height.
    interior = minimum_filter(clear, size=81, mode="constant")
    assert interior.sum() > 1000, "No clear interior in the annual Cape fixture"
    for name in ("map_normal", "normal"):
        red = read(name)[:, :, 0]
        rates = [(red[labels == i] > 45).mean() for i in range(5)]
        print(name, "visible fraction by class", np.round(rates, 3))
        assert np.all(np.diff(rates) > .035), "Cover classes lack visual separation"
        assert rates[0] < .01 and rates[-1] > .85, "Clear or overcast class mismatch"
        assert red[interior].max() <= 17, f"Cloud in clear column of {name}"
    print(f"Checked {interior.sum()} interior pixels in each view.")
    rows = []
    for label, frames in [("Globe", (globe, read("globe_normal"))),
                          ("Map\n149.81 km", (orbit, read("map_normal"))),
                          ("Flight\n149.81 km", (local, normal))]:
        cells = [np.asarray(Image.fromarray(a).resize((560, 315), Image.Resampling.LANCZOS))
                 for a in frames]
        rows.append((label, cells))
    panel(folder.parent / "semantics.png", "Cloud semantics   /   Cape Canaveral",
          "Dark = clear, blue = few, green = scattered, orange = broken, white = overcast. Estimated visible cover.",
          ["Regional cover  /  overlay on", "Clouds  /  overlay off"], rows)
    print("Matched full-resolution map and flight overlays. All five cover classes present.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    check(parser.parse_args().folder)
