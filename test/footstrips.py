#!/usr/bin/env python3
"""usbtool ui-preview: stack the footer strips (y 650..720) of 1280x720 PNGs written by ppm2png.py into one PNG.
Usage: python3 -I test/footstrips.py OUT.png IN.png...  (ui-preview/footer-before.png = the same strips from 5.2.1)"""
import struct, sys, zlib
def read(p):
    d = open(p, 'rb').read(); i = 8; idat = b''; w = h = 0
    while i < len(d):
        n, = struct.unpack('>I', d[i:i+4]); t = d[i+4:i+8]; c = d[i+8:i+8+n]; i += 12 + n
        if t == b'IHDR': w, h = struct.unpack('>II', c[:8])
        if t == b'IDAT': idat += c
    raw = zlib.decompress(idat); st = w * 3 + 1
    assert all(raw[y * st] == 0 for y in range(h))
    return w, [raw[y * st + 1:(y + 1) * st] for y in range(h)]
def png(w, rows):
    raw = b''.join(b'\0' + r for r in rows)
    ch = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    return b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, len(rows), 8, 2, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 9)) + ch(b'IEND', b'')
out, ins = sys.argv[1], sys.argv[2:]
rows = []
for p in ins:
    w, r = read(p)
    rows += r[650:720] + [b'\x40' * (w * 3)] * 4
open(out, 'wb').write(png(w, rows))
print(out, len(ins), 'strips')
