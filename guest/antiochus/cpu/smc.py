#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate a static G3/G4 guest test and verify every returned word on the host."""
import argparse
import hashlib
from pathlib import Path
import statistics
import struct
import sys

from capsule import BASE,d,x,spr,pack,move
from image import put

GROUP=512
GROUPS=16
MAGIC=0x534d4301
MODES=('fixed','rewrite','page-end','in-flight','data','no-icbi')
BLR=0x4e800020
TB=x(371,24,12,8)  # mftb r24,268 (low word)
PUBLISH=[x(54,0,0,19),x(598,0),x(982,0,0,19),x(598,0),0x4c00012c]
END=0x41454e44


def make(path):
    # The static wrapper supplies r4=slot base, r5=output. Save LR across bctrl.
    code=[spr(14,8),move(15,5)]
    def constant(r,v):
        return [d(15,r,0,v>>16),d(24,r,r,v)]
    def install(off,word):
        code.extend([d(14,19,4,off)]+constant(17,word)+[d(36,17,19,0)]+PUBLISH)
    def emit(v):
        code.extend(constant(24,v)+[d(36,24,15,0),d(14,15,15,4)])
    def tick():
        code.extend([TB,d(36,24,15,0),d(14,15,15,4)])
    def repeat(reg,limit,start):
        code.extend([d(14,reg,reg,1),d(11,0,reg,limit)])
        code.append(d(16,4,2,(start-len(code))*4))  # bne
    emit(MAGIC)
    for i,mode in enumerate(MODES):
        emit(i)
        entry=0x400+i*32
        target=0x2ffc if mode=='page-end' else 0x2000+i*128
        # Keep a direct branch to the slot alive on a separate code page.
        install(entry,0x48000000|(target-entry))
        change=target
        op=d(14,22,0,0)  # li r22,iteration
        body=[op,BLR]
        if mode=='in-flight':
            body=[d(36,17,19,0)]+PUBLISH+[op,BLR]
            change+=24  # replace an instruction ahead of the running PC
        elif mode=='data':
            change+=16  # same cache line, unchanged instructions
            body=[d(32,22,19,0),BLR]
            op=0
        for j,word in enumerate(body):
            install(target+4*j,word)
        code.extend([d(14,19,4,change),d(14,21,4,entry),spr(21,9,True)]+constant(17,op)+[d(14,18,0,0)])
        tick()
        group=len(code)
        code.append(d(14,16,0,0))
        loop=len(code)
        if mode!='fixed':
            code.append(d(14,17,17,1))
        if mode!='in-flight':
            code.append(d(36,17,19,0))
            code.extend(PUBLISH[:2]+PUBLISH[-1:] if mode=='no-icbi' else PUBLISH)
        code.extend([0x4e800421,d(36,22,15,0),d(14,15,15,4)])  # bctrl, record r22
        repeat(16,GROUP,loop)
        tick()
        repeat(18,GROUPS,group)
    emit(END)
    code.extend([x(40,3,5,15),spr(14,8,True),BLR])  # subf r3,r5,r15
    header=pack([MAGIC,len(MODES),GROUPS,0,GROUP]+[0]*3)
    put(path,pack(code),header+hashlib.sha256(header).digest())


def read(path):
    size=2+len(MODES)*(2+GROUPS*(GROUP+1))
    raw=path.read_bytes()
    if len(raw)!=size*4: raise ValueError('wrong length')
    words=iter(struct.unpack('>%dI'%size,raw))
    if next(words)!=MAGIC: raise ValueError('wrong version')
    for i,mode in enumerate(MODES):
        if next(words)!=i: raise ValueError('wrong phase')
        bad=0
        first='-'
        ticks=[]
        start=next(words)
        digest=hashlib.sha256()
        for g in range(GROUPS):
            for j in range(GROUP):
                seen=next(words)
                expected=0 if mode=='fixed' else g*GROUP+j+1
                digest.update(pack([seen]))
                if seen!=expected:
                    if not bad: first='%d/%08x/%08x'%(g*GROUP+j,expected,seen)
                    bad+=1
            end=next(words)
            ticks.append((end-start)&0xffffffff)
            start=end
        yield mode,bad,first,digest.hexdigest(),ticks
    if next(words)!=END: raise ValueError('missing trailer')


def check(path,baseline):
    rows=list(read(path))
    old={k:t for k,b,_,_,t in read(baseline) if not b} if baseline else {}
    print('phase\tstatus\tmismatch\tfirst_index/want/got\tsha256\tmedian_ticks\tlast4/first4\told/new\tticks_per_512')
    failed=False
    for k,b,f,h,t in rows:
        status='INFO' if k=='no-icbi' else ('FAIL' if b else 'PASS')
        failed|=status=='FAIL'
        med=statistics.median(t)
        def ratio(a,b):
            return '%.3f'%(a/b) if a and b else 'NA'
        print(k,status,b,f,h,med,ratio(statistics.median(t[-4:]),statistics.median(t[:4])),
              ratio(statistics.median(old[k]),med) if k in old and status=='PASS' else 'NA',
              ','.join(map(str,t)),sep='\t')
    return int(failed)


if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('command',choices=['build','check'])
    ap.add_argument('file',type=Path)
    ap.add_argument('--before',type=Path)
    a=ap.parse_args()
    try:
        if a.command=='build': make(a.file)
        else: sys.exit(check(a.file,a.before))
    except (ValueError,OSError,struct.error) as exc:
        print('INVALID',exc,file=sys.stderr)
        sys.exit(2)
