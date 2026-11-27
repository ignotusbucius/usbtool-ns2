#!/usr/bin/env python3
"""usbfs2 host test: write one deterministic source tree and print its manifest lines (TSV) for test/host_test.c.

Usage: python3 -I test/mksrc.py <kind> <outdir> <vol>
  kind: small | big | many | tiny
Lines printed: file<TAB>vol<TAB>/path<TAB>size<TAB>sha256 and dir<TAB>vol<TAB>/path<TAB>entries
"""
import hashlib
import os
import random
import sys

kind, out, vol = sys.argv[1], sys.argv[2], sys.argv[3]
rng = random.Random('usbfs2-' + kind)


def data(n):
    return rng.randbytes(n)


SPECS = {
    'small': [
        ('README.TXT', b'usbfs2 host test image\n'),
        ('Long File Name With Spaces.txt', b'long names are read through FatFs LFN\n' * 3),
        ('empty.bin', b''),
        ('one.bin', b'\x5a'),
        ('exact64k.bin', 65536),
        ('Movies/Some Film (2024)/film.mkv', 3 * 1024 * 1024 + 123),
        ('Movies/Some Film (2024)/film.srt', b'1\n00:00:01,000 --> 00:00:02,000\nhello\n'),
        ('Music/track01.flac', 700 * 1024 + 7),
    ],
    'big': [
        ('video/large.mp4', 5 * 1024 * 1024 + 4097),
        ('video/sub dir/deeper/file.txt', b'deep\n'),
        ('Ünïcødé ñame.txt', b'utf-8 name\n'),
        ('odd.bin', 12345),
    ],
    'many': [(f'dir/f{i:04d}_with_a_long_name.dat', 100 + i) for i in range(300)] + [('top.txt', b'top\n')],
    'tiny': [('HELLO.TXT', b'hello from FAT12\n'), ('DATA.BIN', 40000), ('SUB/NESTED.TXT', b'nested\n')],
}

dirs = {}
for rel, content in SPECS[kind]:
    body = data(content) if isinstance(content, int) else content
    path = os.path.join(out, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(body)
    print(f'file\t{vol}\t/{rel}\t{len(body)}\t{hashlib.sha256(body).hexdigest()}')
    parts = rel.split('/')
    for i in range(len(parts)):
        parent = '/' + '/'.join(parts[:i])
        dirs.setdefault(parent, set()).add(parts[i])
for d in sorted(dirs):
    print(f'dir\t{vol}\t{d}\t{len(dirs[d])}')
