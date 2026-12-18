#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate Retro68 MacBinary. Fix only the two dates and the header CRC."""
import argparse
import re
import secrets
import binascii
import subprocess
from pathlib import Path
import struct


def forks(data):
    if (len(data) < 128 or data[:12] != b'\0\x0aAntiochus9' or data[65:73] != b'APPLAnG9'
            or binascii.crc_hqx(data[:124], 0) != int.from_bytes(data[124:126], 'big')):
        raise ValueError('not an intact Antiochus9 MacBinary header')
    size, res = struct.unpack_from('>II', data, 83)
    off = 128 + ((size + 127) // 128) * 128
    pef = data[128:128 + size]
    resource = data[off:off + res]
    if (len(pef) != size or not pef.startswith(b'Joy!peffpwpc') or len(resource) != res
            or b'cfrg' not in resource or b'SIZE' not in resource):
        raise ValueError('missing PEF, cfrg or SIZE')
    return pef, resource


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('file', type=Path)
    dest = cli.add_mutually_exclusive_group(required=True)
    dest.add_argument('--normalize', type=Path, metavar='PEF')
    dest.add_argument('--install', type=Path, metavar='NEW_TEST_FOLDER')
    cli.add_argument('--profile', default='all')
    cli.add_argument('--watch', action='store_true', help='OS 9 test clone with private guest Scrap')
    args = cli.parse_args()
    if not re.fullmatch(r'[a-z0-9-]{1,79}', args.profile) or (args.normalize and (args.watch or args.profile != 'all')):
        cli.error('invalid install profile')
    raw = args.file.read_bytes()
    pef, rsrc = forks(raw)
    if args.normalize:
        if pef != args.normalize.read_bytes():
            raise ValueError('MacBinary data fork differs from linked PEF')
        data = bytearray(raw)
        struct.pack_into('>II', data, 91, 3786912000, 3786912000)
        struct.pack_into('>H', data, 124, binascii.crc_hqx(data[:124], 0))
        if forks(data) != (pef, rsrc):
            raise ValueError('fork changed')
        args.file.write_bytes(data)
    else:
        args.install.mkdir()
        app = args.install / 'Antiochus9'
        app.write_bytes(pef)
        fork = app / '..namedfork' / 'rsrc'
        fork.write_bytes(rsrc)
        info = (b'APPLAnG9' + bytes(24)).hex()
        subprocess.run(['/usr/bin/xattr', '-wx', 'com.apple.FinderInfo', info, app.resolve()], check=True)
        saved = subprocess.check_output(['/usr/bin/xattr', '-px', 'com.apple.FinderInfo', app.resolve()])
        if (app.read_bytes() != pef or fork.read_bytes() != rsrc
                or bytes.fromhex(saved.decode())[:8] != b'APPLAnG9'):
            raise ValueError('installation failed fork or FinderInfo check')
        token = secrets.token_hex(8) if args.watch else ''
        prefix = 'watch ' + token + ' ' if token else ''
        (args.install / 'Antiochus.run').write_bytes((prefix + args.profile + '\n').encode())
        if token:
            print(token)


if __name__ == '__main__':
    main()
