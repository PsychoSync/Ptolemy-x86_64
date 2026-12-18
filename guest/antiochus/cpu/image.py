#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Wrap the relocation-free PowerPC text and a frozen packet as a 32-bit Mach-O."""
import argparse
import hashlib
import struct
from pathlib import Path
from capsule import BASE, d,move,x,pack

INPUT=0x01000000
OUTPUT=0x19000000
LIMIT=0x01000000


def segment(name,va,size,off,filesz,perm):
    return struct.pack('>2I16s8I',1,56,name.encode(),va,size,off,filesz,perm,perm,0,0)


def put(path,code,blob):
    if len(code)>4096 or len(code)%4 or not code: raise ValueError('invalid core')
    if hashlib.sha256(blob[:32]+blob[64:]).digest()!=blob[32:64]: raise ValueError('bad packet digest')
    # Darwin PPC returns one instruction past the error branch on a successful sc.
    start=[0x54210036,d(37,1,1,-80),d(15,3,0,INPUT>>16),d(15,4,0,BASE>>16),d(15,5,0,OUTPUT>>16),
           d(15,6,0,LIMIT>>18),0x48000001|(0x800-24),0x2c030000,0x41820034,
           move(14,3),move(5,3),d(15,4,0,OUTPUT>>16),d(14,3,0,1),d(14,0,0,4),
           0x44000002,0x48000018,x(0,0,3,14),0x40820010,d(14,3,0,0),0x4800000c,
           0x60000000,d(14,3,0,2),d(14,0,0,1),0x44000002,0x7fe00008]
    data=blob+bytes((-len(blob))%4096)
    commands=b''.join([segment('__PAGEZERO',0,4096,0,0,0),
        segment('__TEXT',4096,8192,0,8192,5),segment('__DATA',INPUT,len(data),8192,len(data),1),
        segment('__SLOTS',BASE,32768,0,0,7),segment('__OUT',OUTPUT,LIMIT,0,0,3),
        pack([5,176,1,40,0x1800]+[0]*39)])
    header=pack([0xfeedface,18,0,2,6,len(commands),1])+commands
    image=(header.ljust(0x800,b'\0')+pack(start)).ljust(4096,b'\0')+code.ljust(4096,b'\0')+data
    path.write_bytes(image)
    path.chmod(0o755)


if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('dir',type=Path)
    ap.add_argument('core',type=Path)
    args=ap.parse_args()
    put(args.dir/'antiochus-cpu',args.core.read_bytes(),(args.dir/'cases.bin').read_bytes())
