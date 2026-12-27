#!/usr/bin/env python3
"""Compare two map files made by newconformist (-sm, or -sma with extension .maps).

Reports the largest differences in X and Y (X up to a constant: it is not determined in
rings), and the hyperbolic distance between the points assigned to the same pixel. An
image is drawn with roughly pi / (width of the limb) units per pixel.

Exits with status 1 if shapes differ or the distance tolerance is exceeded anywhere where
the reference point is at most --depth from the axis of the band. Farther away, the
errors of the builtin solver become visible, so it cannot serve as a reference."""

import argparse
import sys
import numpy as np

LD = np.dtype(np.longdouble)
assert LD.itemsize == 16, "map files contain x86-64 long doubles"
INNER = (1, 2, 3)


def layers(fname):
    """yields (types, sides, x) for the main map and then for every joined one"""
    data = open(fname, "rb").read()
    sx, sy = np.frombuffer(data, "<i4", 2)
    n = int(sx) * int(sy)
    if not fname.endswith(".maps"):
        a = np.frombuffer(data, np.dtype([("x", LD, 2), ("t", "<i4")]), n, 8)
        t = a["t"].reshape(sy, sx)
        yield t, np.zeros_like(t), a["x"].reshape(sy, sx, 2)
        return
    nsides, = np.frombuffer(data, "<i4", 1, 8)
    pos = 12

    def layer():
        nonlocal pos
        t = np.zeros(n, "i4"); s = np.zeros(n, "i4"); x = np.zeros((n, 2), LD)
        for k in range(n):
            t[k] = data[pos]
            s[k] = int.from_bytes(data[pos + 1:pos + 5], "little")
            pos += 5
            if t[k] in INNER:
                x[k] = np.frombuffer(data, LD, 2, pos)
                pos += 32
        return t.reshape(sy, sx), s.reshape(sy, sx), x.reshape(sy, sx, 2)

    yield layer()
    for i in range(nsides):
        parent, = np.frombuffer(data, "<i4", 1, pos + 20)
        pos += 24
        if parent != i:
            yield layer()


def band_y(y):
    return -2 * np.arctanh(np.tan((2 * y - 1) * LD.type(np.pi) / 4))


def compare(a, b):
    """yields (name, max dx, max dy, distances, depths) for every side"""
    (ta, sa, xa), (tb, sb, xb) = a, b
    inner = np.isin(ta, INNER)
    if ta.shape != tb.shape or (ta != tb).any() or (sa != sb)[inner].any():
        sys.exit("FAILED: the shapes differ")
    for side in np.unique(sa[inner]):
        m = inner & (sa == side)
        d = xb - xa
        d[..., 0] -= np.median(d[m][:, 0])
        # scale of X versus Y, as in 'measure'
        q = m[:-1, :-1] & m[1:, :-1] & m[:-1, 1:]
        gx = np.stack([xa[:-1, 1:] - xa[:-1, :-1], xa[1:, :-1] - xa[:-1, :-1]])[:, q]
        g = np.hypot(gx[0], gx[1])
        ok = g[:, 1] > 1e-9
        scale = np.median(g[ok, 0] / g[ok, 1])
        dx = d[m][:, 0] / scale * LD.type(np.pi)
        with np.errstate(all="ignore"):
            ya, yb = band_y(xa[m][:, 1]), band_y(xb[m][:, 1])
            # cosh(dist) - 1
            c = 2 * np.sinh((ya - yb) / 2) ** 2 + 2 * np.cosh(ya) * np.cosh(yb) * np.sinh(dx / 2) ** 2
            dist = 2 * np.arcsinh(np.sqrt(c / 2))
        yield side, abs(d[m][:, 0]).max(), abs(d[m][:, 1]).max(), dist, abs(ya)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("reference")
    ap.add_argument("other")
    ap.add_argument("--tolerance", type=float, default=1e-3, help="hyperbolic distance (default: %(default)s)")
    ap.add_argument("--depth", type=float, default=15, help="default: %(default)s")
    args = ap.parse_args()
    failed = False
    la, lb = list(layers(args.reference)), list(layers(args.other))
    if len(la) != len(lb):
        sys.exit("FAILED: numbers of maps differ")
    for i, (a, b) in enumerate(zip(la, lb)):
        for side, ex, ey, dist, depth in compare(a, b):
            print(f"map {i} side {side}: {len(dist)} points, dx {ex:.1e} dy {ey:.1e}, distance by depth:", end="")
            for lo in range(0, 50, 10):
                m = (depth >= lo) & (depth < lo + 10)
                if m.any():
                    print(f" {lo}+: {np.nanmax(dist[m]):.1e}", end="")
            print()
            checked = depth <= args.depth
            if not (dist[checked] <= args.tolerance).all():
                failed = True
    print("FAILED" if failed else "OK")
    sys.exit(failed)


if __name__ == "__main__":
    main()
