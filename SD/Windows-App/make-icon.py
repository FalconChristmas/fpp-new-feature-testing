#!/usr/bin/env python3
"""Writes FPP.ico from www/images/redesign/app-icon.svg, the web UI's icon.

Needs rsvg-convert (librsvg).  Run it when that picture changes; the .ico is in
git because a Windows build has nothing to draw an SVG with.
"""
import os
import struct
import subprocess

here = os.path.dirname(os.path.abspath(__file__))
svg = os.path.join(here, "../../www/images/redesign/app-icon.svg")
sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
pngs = [subprocess.run(["rsvg-convert", "-w", str(s), "-h", str(s), svg], check=True, stdout=subprocess.PIPE).stdout
        for s in sizes]
at = 6 + 16 * len(sizes)
head = struct.pack("<HHH", 0, 1, len(sizes))
for s, p in zip(sizes, pngs):
    head += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(p), at)
    at += len(p)
with open(os.path.join(here, "FPP.ico"), "wb") as f:
    f.write(head + b"".join(pngs))
