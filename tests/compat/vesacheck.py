#!/usr/bin/env python3
"""Check a QEMU screendump of tests/compat/vesa.c: a picture of 640x480 (or
of the size given; or a whole multiple of it), its upper half red, its
lower half green, black around it.

Usage: vesacheck.py shot.ppm [width height]"""
import sys


def main():
    W, H = (int(sys.argv[2]), int(sys.argv[3])) if len(sys.argv) > 3 else (640, 480)
    d = open(sys.argv[1], "rb").read()
    parts = d.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    px = parts[3]

    def kind(x, y):
        o = (y * w + x) * 3
        r, g, b = px[o:o + 3]
        if r > 200 and g < 60 and b < 60:
            return "red"
        if g > 200 and r < 60 and b < 60:
            return "green"
        return "other"

    rows = [y for y in range(h) if kind(w // 2, y) != "other"]
    cols = [x for x in range(w) if kind(x, h // 2 - 2) != "other"]
    if not rows or not cols:
        print("     %dx%d: no picture" % (w, h))
        return 1
    top, bottom, left, right = rows[0], rows[-1] + 1, cols[0], cols[-1] + 1
    pw, ph = right - left, bottom - top
    k = pw // W
    mid = top + ph // 2
    good = (k >= 1 and pw == W * k and ph == H * k and len(rows) == ph and len(cols) == pw and
            all(kind(x, y) == "red" for x in (left, w // 2, right - 1) for y in (top, mid - 1)) and
            all(kind(x, y) == "green" for x in (left, w // 2, right - 1) for y in (mid, bottom - 1)))
    print("     %dx%d, the picture %dx%d at %d,%d; red down to line %d" % (w, h, pw, ph, left, top, mid - 1 - top))
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
