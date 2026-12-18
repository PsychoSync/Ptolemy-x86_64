#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""New, single-use HFS+ drive or readback from a stopped guest."""
import argparse
import runpy
import subprocess
import tempfile
from pathlib import Path
from contextlib import closing
from compare import packet,states

ROOT=Path(__file__).resolve().parents[3]


def main():
    p=argparse.ArgumentParser()
    p.add_argument('mode',choices=['new','get'])
    p.add_argument('folder',type=Path)
    p.add_argument('disk',type=Path)
    p.add_argument('dest',nargs='?',type=Path)
    p.add_argument('--root',type=Path,default=ROOT)
    p.add_argument('--native',type=Path)
    p.add_argument('--smc',action='store_true')
    p.add_argument('--perf',action='store_true')
    a=p.parse_args()
    if a.perf:
        import perf
        if a.native or a.smc:p.error('use the fixed timing image')
        vmx=packet(a.folder)[0]['vmx']
        with tempfile.TemporaryDirectory() as d:
            image=Path(d)/'perf'
            perf.make(image,vmx)
            code=image.read_bytes()
        if (a.folder/'ac1-perf').read_bytes()!=code:p.error('timing binary changed')
    elif a.smc:
        import smc
        if a.native: p.error('use the fixed SMC image')
        with tempfile.TemporaryDirectory() as d:
            image=Path(d)/'smc'
            smc.make(image)
            code=image.read_bytes()
        if (a.folder/'antiochus-smc').read_bytes()!=code: p.error('SMC binary changed')
    else:
        _,raw=packet(a.folder)
        exe=a.native or a.folder/'antiochus-cpu'
        code=exe.read_bytes()
        if not code.startswith(b'\xfe\xed\xfa\xce') or raw not in code:
            p.error('wrong binary or packet')
    HFS=runpy.run_path(str(a.root/'tools/hfs-read.py'))['HFS']
    if a.mode=='new':
        if a.disk.exists() or a.disk.suffix!='.cdr' or a.dest: p.error('use a new .cdr file')
        with tempfile.TemporaryDirectory() as d:
            f=Path(d)/'antiochus-cpu'
            f.write_bytes(code)
            f.chmod(0o755)
            subprocess.run(['hdiutil','create','-size','32m','-fs','HFS+','-layout','SPUD',
                            '-volname','AC1','-srcfolder',d,'-format','UDTO',a.disk],check=True)
    elif not a.dest: p.error('get requires a new output file')
    with closing(HFS(a.disk)) as fs:
        if fs.file('/antiochus-cpu')!=code: p.error('executable changed')
        if a.mode=='get':
            data=fs.file('/state.bin')
            with a.dest.open('xb') as f: f.write(data)
            if a.perf:
                print(len(perf.timings(data,vmx,1)),"timed pages")
                return
            if a.smc: raise SystemExit(smc.check(a.dest,None))
            print(sum(1 for _ in states(a.dest,raw)),'complete cases')


if __name__=='__main__': main()
