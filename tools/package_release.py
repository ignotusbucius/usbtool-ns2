#!/usr/bin/env python3
"""Package the Switch NRO and notices without SDK build-machine paths."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import zipfile


def clean_nro(raw):
    if raw[0x10:0x14] != b'NRO0':
        raise ValueError('not an NRO')
    offset, size = struct.unpack_from('<II', raw, 0x28)
    if offset < 0x40 or offset + size > len(raw):
        raise ValueError('invalid NRO read-only section')
    # These two strings are diagnostic source filenames in the prebuilt Newlib.
    # Keep the NRO layout, all instructions, and every other byte unchanged.
    pattern = rb'/(?:home|var/home)/[A-Za-z0-9._+/-]+?/newlib/libc/stdlib/(dtoa|mprec)\.c(?=\x00)'
    out = bytearray(raw)
    for m in re.finditer(pattern, raw[offset:offset + size]):
        label = b'newlib/libc/stdlib/' + m[1] + b'.c'
        out[offset + m.start():offset + m.end()] = label.ljust(len(m[0]), b'\0')
    if re.search(rb'/(?:home|var/home|Users)/', out):
        raise ValueError('unexpected build-machine path in NRO; inspect before release')
    return bytes(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', default='5.3.7')
    args = parser.parse_args()
    if not re.fullmatch(r'\d+\.\d+\.\d+', args.version):
        parser.error('expected a version of the form MAJOR.MINOR.PATCH')
    root = Path(__file__).resolve().parent.parent
    dist = root / 'dist'
    dist.mkdir(exist_ok=True)
    archive = dist / f'usbtool-ns2-v{args.version}.zip'
    files = {'switch/usbtool.nro': clean_nro((root / 'usbtool.nro').read_bytes())}
    for name in ['THIRD_PARTY_NOTICES.md', 'fonts/OFL.txt', 'usbfs2rw/third_party/fatfs/LICENSE.txt']:
        files[name] = (root / name).read_bytes()
    for notice in sorted((root / 'licenses').glob('*.txt')):
        files[notice.relative_to(root).as_posix()] = notice.read_bytes()
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, data in files.items():
            item = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            item.external_attr = 0o100644 << 16
            item.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(item, data, compresslevel=9)
    sha = hashlib.sha256(archive.read_bytes()).hexdigest()
    (dist / 'SHA256SUMS').write_text(f'{sha}  {archive.name}\n', encoding='ascii')
    print(f'{sha}  {archive.name}')


if __name__ == '__main__':
    main()
