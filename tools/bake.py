"""Bake a periodic RGBA volume. The last array index before channels is X."""
import sys
from pathlib import Path

import numpy as np
from scipy.ndimage import zoom
from scipy.spatial import cKDTree

SIZE = 128


def bake():
    rng = np.random.default_rng(73129)

    def smooth(n):
        grid = rng.standard_normal((n,) * 3, dtype=np.float32)
        field = zoom(grid, SIZE / n, mode='grid-wrap', grid_mode=True)
        return (field - field.mean()) / field.std()

    def bubbles(n):
        # One random centre per cell, with toroidal distances across all faces.
        cells = np.indices((n,) * 3).reshape(3, -1).T
        tree = cKDTree(cells + rng.random(cells.shape), boxsize=n)
        xyz = np.indices((SIZE,) * 3, dtype=np.float32).reshape(3, -1).T
        distance = tree.query(xyz * (n / SIZE), workers=-1)[0]
        return 1 - np.minimum(1, distance.reshape((SIZE,) * 3).astype('f'))

    billow = bubbles(8)
    medium = bubbles(16)
    fine = bubbles(32)
    shape = .48 + .127*smooth(4) + .067*smooth(9) + .04*smooth(22)
    shape += .38*(billow-.48) + .18*(medium-.48) + .09*(fine-.48)
    # Favor broad cells for coherent silhouettes. Add
    # smaller cells in the shader where the ray can resolve them.
    detail = .69*billow + .22*medium + .09*fine + .018*smooth(45)
    weather = .5 + .167*smooth(3) + .081*smooth(6) + .045*smooth(14) + .023*smooth(31)
    curl = .5 + .155*smooth(5) + .068*smooth(12) + .034*smooth(27)
    data = np.stack((shape, detail, weather, curl), axis=-1)
    return np.rint(data.clip(0, 1)*255).astype('u1')


if __name__ == '__main__':
    volume = bake()
    print('Channel means, standard deviations', volume.mean((0,1,2)), volume.std((0,1,2)))
    volume.tofile(Path(sys.argv[1]))
