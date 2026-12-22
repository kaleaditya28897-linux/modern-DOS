#!/usr/bin/env python3
"""The picture of a framebuffer that is memory above 4GB (the loader's
\\MDOS\\FBHIGH switch): QEMU's display does not show it, so it is read
from the machine's memory.

Usage: fbhighshot.py debug.log monitor.sock gfx.ppm text.ppm
Waits for "GFXTEST: drawn" and saves the picture, then for "GFXTEST: text
mode again" and saves the text screen; then it ends QEMU.
"""
import os
import re
import socket
import sys
import time


def wait(log, what, deadline):
    while time.time() < deadline:
        try:
            data = open(log, "rb").read()
            if what in data:
                return data
        except OSError:
            pass
        time.sleep(0.2)
    return None


def save(sock, at, w, h, pitch, out):
    raw = out + ".raw"
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock)
    s.sendall(("pmemsave 0x%x %d %s\n" % (at, pitch * 4 * h, raw)).encode())
    time.sleep(2)
    s.close()
    data = open(raw, "rb").read()
    with open(out, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        for y in range(h):
            row = data[y * pitch * 4:y * pitch * 4 + w * 4]
            rgb = bytearray(w * 3)
            rgb[0::3] = row[2::4]           # blue, green, red, unused
            rgb[1::3] = row[1::4]
            rgb[2::3] = row[0::4]
            f.write(rgb)
    os.unlink(raw)


def main():
    log, sock, gfx, text = sys.argv[1:5]
    deadline = time.time() + 170
    data = wait(log, b"GFXTEST: drawn", deadline)
    if not data:
        return 1
    m = re.search(rb"fbcon: (\d+)x(\d+) framebuffer at ([0-9A-Fa-f]+), pitch (\d+)", data)
    if not m:
        return 1
    w, h, at, pitch = int(m.group(1)), int(m.group(2)), int(m.group(3), 16), int(m.group(4))
    time.sleep(0.5)
    save(sock, at, w, h, pitch, gfx)
    if not wait(log, b"GFXTEST: text mode again", deadline):
        return 1
    time.sleep(3)
    save(sock, at, w, h, pitch, text)
    q = socket.socket(socket.AF_UNIX)
    q.connect(sock)
    q.sendall(b"quit\n")
    time.sleep(0.5)
    return 0


if __name__ == "__main__":
    sys.exit(main())
