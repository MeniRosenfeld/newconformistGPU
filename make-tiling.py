#!/usr/bin/env python3
"""Draws the tiling of the hyperbolic plane by regular hexagons and heptagons (a "soccer ball" with
heptagons instead of pentagons) in the Poincare disk model. The result has the same symmetries as
the zebra pattern, so it can be used with -zebra, and by the Bad Apple maker.

Example (Bad Apple patterns):
  ./make-tiling.py badapple-black.png --tiles 000000 --lines ffffff
  ./make-tiling.py badapple-white.png --tiles ffffff --lines 000000"""

import argparse
from math import acosh, asin, cos, cosh, pi, sin, sinh
import numpy as np
from PIL import Image


def geometry():
    """distances from the center of a heptagon to its sides, and to the next heptagon (halved)"""
    angle = lambda n, a: 2 * asin(cos(pi / n) / cosh(a / 2))
    lo, hi = 1e-3, 3
    for _ in range(200):
        edge = (lo + hi) / 2
        if 2 * angle(6, edge) + angle(7, edge) > 2 * pi:
            lo = edge
        else:
            hi = edge
    return acosh(cos(angle(7, lo) / 2) / sin(pi / 7)), acosh(cos(pi / 3) / sin(pi / 7))


SIDE, HALFWAY = geometry()


def classify(x, y, z):
    """for points in Minkowski coordinates: are they in heptagons, and the distance to the closest line"""
    sector = 2 * pi / 7
    while True:
        # rotate so that the closest of the adjacent heptagons is in direction 0, and go there if it is closer
        k = np.round(np.arctan2(y, x) / sector) * sector
        c, s = np.cos(k), np.sin(k)
        x, y = c * x + s * y, c * y - s * x
        d = x * cosh(HALFWAY) - z * sinh(HALFWAY)
        move = d > 1e-12
        if not move.any():
            break
        x, z = (np.where(move, x - 2 * d * cosh(HALFWAY), x), np.where(move, z - 2 * d * sinh(HALFWAY), z))
    y = abs(y)
    u = x * cos(pi / 7) + y * sin(pi / 7)
    h = np.arcsinh(u * cosh(SIDE) - z * sinh(SIDE))
    return h < 0, np.where(h < 0, -h, np.minimum(h, np.arcsinh(y)))


def color(s):
    s = s.lstrip("#")
    if len(s) != 6:
        raise argparse.ArgumentTypeError("a color should be given as RRGGBB")
    return np.array([int(s[i:i + 2], 16) for i in (0, 2, 4)], float)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("output")
    ap.add_argument("--size", type=int, default=8192, help="width and height in pixels (default: 8192)")
    ap.add_argument("--tiles", type=color, default="000000", help="color of the tiles")
    ap.add_argument("--heptagons", type=color, help="color of the heptagons, if different")
    ap.add_argument("--lines", type=color, default="ffffff", help="color of the lines")
    ap.add_argument("--width", type=float, default=.042, help="width of the lines, in hyperbolic units (default: 0.042)")
    a = ap.parse_args()
    heptagons = a.tiles if a.heptagons is None else a.heptagons
    n = a.size
    image = np.zeros((n, n, 3), np.uint8)
    for y0 in range(0, n, 128):
        X, Y = np.meshgrid((np.arange(n) + .5) / n * 2 - 1, (np.arange(y0, min(y0 + 128, n)) + .5) / n * 2 - 1)
        q = X * X + Y * Y
        inside = q < .9985
        X, Y, q = X[inside], Y[inside], q[inside]
        hep, d = classify(2 * X / (1 - q), 2 * Y / (1 - q), (1 + q) / (1 - q))
        # smooth edges; a pixel is that large at this point
        pixel = 2 / (1 - q) * 2 / n
        line = np.clip((a.width / 2 - d) / pixel + .5, 0, 1)[:, None]
        part = image[y0:y0 + 128]
        part[inside] = np.round(line * a.lines + (1 - line) * np.where(hep[:, None], heptagons, a.tiles))
        part[~inside] = a.lines
    Image.fromarray(image).save(a.output, compress_level=3)
