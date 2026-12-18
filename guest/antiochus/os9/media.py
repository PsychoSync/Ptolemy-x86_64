#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Create a disposable APM/HFS+ USB disk or read the stopped VM's --usb-save output."""
import argparse
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
from macbin import forks

here = Path(__file__).resolve().parent


def folder(hfs, parent, name):
    kind, entry = hfs.entries[parent, name]
    if kind != 1:
        raise ValueError('not a directory')
    return int.from_bytes(entry[8:12], 'big')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--reader', type=Path, default=here.parents[2] / 'tools/hfs-read.py')
    cmds = p.add_subparsers(dest='cmd', required=True)
    new = cmds.add_parser('new')
    new.add_argument('binary', type=Path)
    new.add_argument('disk', type=Path)
    new.add_argument('--profile', default='gl')
    new.add_argument('--watch', action='store_true')
    new.add_argument('--native', choices=['legacy','tiger'], help='use Antiochus.app instead of MacBinary')
    get = cmds.add_parser('get')
    get.add_argument('disk', type=Path)
    get.add_argument('dest', type=Path)
    args = p.parse_args()
    reader = runpy.run_path(str(args.reader))['HFS']
    if args.cmd == 'new':
        if args.disk.suffix != '.cdr' or args.disk.exists():
            p.error('provide a new .cdr path')
        if args.native:
            if args.watch or not re.fullmatch(r'gl|(?:scan(?:[01][0-9]|2[0-3])-)?pharos-(?:gl|r300)',args.profile):
                p.error('native profiles: gl, pharos-gl, pharos-r300, without --watch')
        else:
            pef, rsrc = forks(args.binary.read_bytes())
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'files'
            src.mkdir()
            if args.native:
                dest = src / 'Test'
                dest.mkdir()
                bundle = dest / 'Antiochus.app'
                shutil.copytree(args.binary,bundle)
                exe = bundle / 'Contents/MacOS/Pharos'
                if exe.read_bytes()[:8]!=b'\xfe\xed\xfa\xce\x00\x00\x00\x12':
                    p.error('expected a PPC Mach-O binary')
                if args.native=='legacy':
                    runpy.run_path(str(args.reader.with_name('build-guest-media.py')))['without_libmx'](exe)
                exe.chmod(0o755)
                (dest/'Antiochus.run').write_text(args.profile+'\n')
                token = b''
            else:
                cmd = [sys.executable, '-B', here / 'macbin.py', args.binary, '--install', src / 'Test',
                       '--profile', args.profile]
                token = subprocess.check_output(cmd + (['--watch'] if args.watch else []))
            subprocess.run(['hdiutil', 'create', '-size', '32m', '-fs', 'HFS+', '-layout', 'SPUD',
                            '-volname', 'A9', '-srcfolder', src, '-format', 'UDTO', args.disk], check=True, stdout=sys.stderr)
            disk = reader(args.disk)
            try:
                d = folder(disk, 2, 'Test')
                if args.native:
                    if disk.file('/Test/Antiochus.app/Contents/MacOS/Pharos')!=exe.read_bytes() or (
                            disk.file('/Test/Antiochus.run')!=(dest/'Antiochus.run').read_bytes()):
                        raise ValueError('native application corrupted in transit')
                else:
                    _, entry = disk.entries[d, 'Antiochus9']
                    if (entry[48:56] != b'APPLAnG9' or disk.file('/Test/Antiochus9') != pef
                            or disk.fork(entry[168:248], 65536) != rsrc
                            or disk.file('/Test/Antiochus.run') != (src / 'Test/Antiochus.run').read_bytes()):
                        raise ValueError('application corrupted in transit')
            finally:
                disk.close()
            sys.stdout.buffer.write(token)
    else:
        disk = reader(args.disk)
        try:
            d = folder(disk, folder(disk, 2, 'Test'), 'Antiochus 0001')
            args.dest.mkdir()
            for (parent, name), (kind, entry) in disk.entries.items():
                if parent == d and kind == 2 and re.fullmatch(r'result\.txt|[0-9]{4}-(?:[0-2]-)?[adks]\.ppm|[0-9]{4}-[01]\.png',name):
                    data = disk.fork(entry[88:168], 8*1024*1024)
                    with (args.dest / name).open('xb') as output:
                        output.write(data)
            if not (args.dest / 'result.txt').exists():
                raise ValueError('result journal missing')
        finally:
            disk.close()


if __name__ == '__main__':
    main()
