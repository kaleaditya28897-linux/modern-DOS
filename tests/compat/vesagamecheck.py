#!/usr/bin/env python3
"""Check the pictures of tests/compat/game.sh liquivesa: Liquid War on a
UEFI boot in the VESA mode 101h (640x480 in 256 colours, through Allegro's
VESA 2.0 driver and the protected mode interface).

The menu (pictures before the 8th) must stand still, fill 640x480 in the
middle of the framebuffer from its left edge to its right one, in many
colours, with black around it; the pictures of the match after it must
change.

Usage: vesagamecheck.py uefi-prefix debug.log"""
import glob
import sys

W, H = 640, 480


def load(path):
    d = open(path, "rb").read()
    parts = d.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]


def main():
    prefix, log = sys.argv[1:3]
    good = True
    if b"vga: VESA mode 101h" not in open(log, "rb").read():
        print("     the game did not set VESA mode 101h")
        good = False
    shots = sorted(glob.glob(prefix + "-[0-9][0-9].ppm"))
    if len(shots) < 24:
        print("     %d pictures, not 24" % len(shots))
        return 1
    pics = [load(p) for p in shots]
    menu = next((pics[n] for n in range(1, 8) if pics[n][2] == pics[n - 1][2]), None)
    if not menu:
        print("     no menu that stands still")
        return 1
    w, h, px = menu
    s = min(w // W, h // H)
    x0, y0 = (w - W * s) // 2, (h - H * s) // 2
    colours, left, right, outside = set(), w, 0, 0
    for y in range(0, h, 2):
        row = px[y * w * 3:(y + 1) * w * 3]
        for x in range(w):
            c = row[x * 3:x * 3 + 3]
            if c == b"\0\0\0":
                continue
            if x0 <= x < x0 + W * s and y0 <= y < y0 + H * s:
                colours.add(c)
                left, right = min(left, x), max(right, x)
            else:
                outside += 1
    wide = right - left + 1
    print("     the menu: %d colours, %d of %d pixels wide, %d pixels around it" % (len(colours), wide, W * s, outside))
    if len(colours) < 32 or wide < W * s * 95 // 100 or outside:
        good = False
    match = [p[2] for p in pics[10:]]
    changes = sum(1 for a, b in zip(match, match[1:]) if a != b)
    print("     the match: %d of %d pictures differ from the one before" % (changes, len(match) - 1))
    if changes < len(match) // 2 or any(m == menu[2] for m in match[2:]):
        good = False
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
