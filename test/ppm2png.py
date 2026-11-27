#!/usr/bin/env python3
"""usbcopy ui-preview: every <name>.ppm (binary P6, 8-bit) in SRC -> <name>.png in DST (zlib, filter 0; stdlib only).
Usage: python3 -I test/ppm2png.py SRC DST"""
import os
import struct
import sys
import zlib


def png(w, h, rgb):
    raw = b''.join(b'\0' + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


src, dst = sys.argv[1], sys.argv[2]
names = sorted(f for f in os.listdir(src) if f.endswith('.ppm'))
for f in names:
    d = open(os.path.join(src, f), 'rb').read()
    parts = d.split(b'\n', 3)
    assert parts[0] == b'P6' and parts[2] == b'255', f
    w, h = map(int, parts[1].split())
    out = os.path.join(dst, f[:-4] + '.png')
    open(out, 'wb').write(png(w, h, parts[3][:w * h * 3]))
    print(f'{out} {w}x{h} {os.path.getsize(out)} bytes')
print(f'ppm2png: {len(names)} frames')
