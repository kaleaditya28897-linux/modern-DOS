#!/usr/bin/env python3
"""Check a screendump of tests/compat/cga.c in a CGA graphics mode. Modes
04h, 05h: blue at the left, green above, red in the middle, brown below,
the green line, brown text. Mode 06h: white above, black below, the white
line, white text.

The emulated VGA card shows the mode at 640x400; the monitor's VGA on a
UEFI boot enlarges it by a whole factor in the middle of the framebuffer.

Usage: cgacheck.py shot.ppm mode(hex)"""
import sys


def main():
    d = open(sys.argv[1], "rb").read()
    mode = int(sys.argv[2], 16)
    w, h = (640, 200) if mode == 6 else (320, 200)
    parts = d.split(b"\n", 3)
    iw, ih = map(int, parts[1].split())
    px = parts[3]
    if ih <= 480:                       # the card's picture
        xs, ys, x0, y0 = iw // w, ih // h, 0, 0
    else:                               # in the middle of a framebuffer
        ya = 2 if mode == 6 else 1
        xs = min(iw // w, ih // (h * ya))
        ys = xs * ya
        x0, y0 = (iw - w * xs) // 2, (ih - h * ys) // 2
    if xs < 1 or ys < 1:
        print("     %dx%d: not a picture of mode %02Xh" % (iw, ih, mode))
        return 1

    def at(x, y):
        o = ((y0 + y * ys + ys // 2) * iw + x0 + x * xs + xs // 2) * 3
        return tuple(px[o:o + 3])

    def near(c, want):
        return all(abs(a - b) <= 14 for a, b in zip(c, want))

    blue, green, red, brown, white, black = (0, 0, 170), (0, 170, 0), (170, 0, 0), (170, 85, 0), \
        (255, 255, 255), (0, 0, 0)
    q = w * 3 // 4
    if mode == 6:
        ly, ink, paper = 135, white, black
        checks = [
            ("white above", at(q, 50), white),
            ("white on an odd line", at(q, 51), white),
            ("black below", at(q, 170), black),
            ("black at the left", at(40, 50), black),
            ("the line", at(w // 2 + 50, ly), white),
            ("over the line", at(w // 2 + 50, ly - 1), black),
            ("beside the line", at(w // 2 + 150, ly), black),
        ]
    else:
        ly, ink, paper = 101, brown, blue
        checks = [
            ("green above", at(q, 30), green),
            ("green on an odd line", at(q, 31), green),
            ("red in the middle", at(q, 90), red),
            ("brown below", at(q, 170), brown),
            ("blue at the left", at(30, 170), blue),
            ("the line", at(w // 2 + 50, ly), green),
            ("over the line", at(w // 2 + 50, ly - 1), red),
            ("beside the line", at(w // 2 + 150, ly), red),
        ]
    bad = [(n, c) for n, c, want in checks if not near(c, want)]
    text = sum(1 for y in range(8, 16) for x in range(8, 24) if near(at(x, y), ink))
    rest = sum(1 for y in range(8, 16) for x in range(8, 24) if near(at(x, y), paper))
    if not (16 <= text <= 77 and rest >= 45):
        bad.append(("the text (%d pixels of it, %d around)" % (text, rest), None))
    print("     mode %02Xh, %dx%d: %s" % (mode, iw, ih, "as expected" if not bad else
                                          "; ".join("%s is %s" % (n, c) if c else n for n, c in bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
