#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Preserve the PEF address evidence. Convert only the result header for offline comparison."""
import argparse,re,struct
from pathlib import Path
from capsule import BASE
from compare import packet,states

def convert(folder,src,out,mode):
    m,raw=packet(folder)
    base,start,end=struct.unpack('>III',(src/'AC1.slot').read_bytes())
    if not base or base&4095 or (start,end)!=(base+8192,base+16384):raise ValueError('bad allocation')
    print('PT_STATS_BLOCK=%08x PT_INTERP_RANGE=%08x-%08x'%(start,start,end))
    if mode:
        log=(src/'console.txt').read_text(errors='replace').lower()
        pages='interpreter pages %08x-%08x user only'%(start,end)
        ref='interpreter first user pc=%08x'%start
        hits=sum(map(int,re.findall(r'\[block %08x: (\d+) passes\]'%start,log)))
        steps=sum(map(int,re.findall(r'interpreter range steps=(\d+)',log)))
        if mode=='ref':
            if pages not in log or ref not in log or steps<len(m['cases'])*(struct.unpack_from('>I',raw,24)[0]+3) or hits:
                raise ValueError('wrong interpreter range or insufficient hits')
        elif 'interpreter pages ' in log or steps or not hits:raise ValueError('JIT not witnessed')
    data=bytearray((src/'AC1.state').read_bytes())
    if struct.unpack_from('>I',data,64)[0]!=base:raise ValueError('slot differs from result')
    struct.pack_into('>I',data,64,BASE)
    with out.open('xb') as f:f.write(data)
    print(sum(1 for _ in states(out,raw)),mode or 'NO ENGINE EVIDENCE')

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('folder',type=Path)
    p.add_argument('src',type=Path,nargs='?')
    p.add_argument('out',type=Path,nargs='?')
    p.add_argument('--mode',choices=('jit','ref'))
    p.add_argument('--traps',action='store_true')
    a=p.parse_args()
    if a.traps:
        actual=struct.unpack('>8I',a.folder.read_bytes())
        print(actual)
        raise SystemExit(int(actual!=(0x41435831,1,2,1,2,1,1,0x41454e44)))
    if not a.out:p.error('packet, folder and new result required')
    convert(a.folder,a.src,a.out,a.mode)
