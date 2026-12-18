#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Disposable Ptolemy guest only. Supervisor entry replaces low vectors, never returns to OF."""
from capsule import d,x,spr,pack
import argparse,struct
from pathlib import Path

ORIGIN=0xc00000
RESULT=0x10000
EA=0x40010000
RFI=0x4c000064
SYNC=0x7c0004ac
ISYNC=0x4c00012c
TB=x(371,7,12,8)


def build(fe=False):
    code=[]
    fields=[]
    emit=code.append
    def pc():return ORIGIN+len(code)*4
    def li(r,v):
        emit(d(15,r,0,v>>16))
        emit(d(24,r,r,v))
    def store(r):emit(d(36,r,31,len(fields)*4))
    def log(key,r,v=None,mask=0xffffffff):
        store(r)
        fields.append((key,v,mask))
    def real():
        emit(d(14,0,0,0))
        emit(x(146,0))
        emit(ISYNC)
    def mark(key,v):
        li(4,v)
        log(key,4,v)
    real()
    li(31,RESULT)
    mark('magic',0x41433142)
    emit(spr(3,287))
    log('pvr',3)
    # Install a two-word stub per vector. Handler records the interrupted context,
    # then resumes from r29 in real mode even for instruction or data misses.
    stubs=[]
    for vector in (0x300,0x400,0x500,0x700,0x800,0x900,0xc00,0xf20):
        li(3,vector)
        li(4,d(14,20,0,vector))
        emit(d(36,4,3,0))
        stubs.append(len(code))
        li(5,0)
        emit(d(36,5,3,4))
        code.extend([x(54,0,0,3),SYNC,x(982,0,0,3),SYNC,ISYNC])
    skip=len(code)
    emit(0)
    handler=pc()
    for i in stubs:
        branch=0x48000002|handler
        code[i:i+2]=[d(15,5,0,branch>>16),d(24,5,5,branch)]
    for r,s in ((21,26),(22,27),(23,19),(24,18)):emit(spr(r,s))
    emit(d(14,25,25,1))
    emit(spr(29,26,True))
    emit(d(14,0,0,0))
    emit(spr(0,27,True))
    emit(RFI)
    code[skip]=0x48000000|(pc()-ORIGIN-4*skip)
    def test(key,ins,vector,cause=0,mask=0,after=0,dsisr=None,delta=0):
        emit(d(14,25,0,0))
        addr=pc()+8
        li(29,addr+4*len(ins))
        code.extend(ins)
        log(key+'.count',25,1)
        log(key+'.vector',20,vector)
        log(key+'.srr0',21,EA if key=='isi' else addr+after+delta)
        log(key+'.srr1',22,cause,mask)
        if dsisr is not None:
            log(key+'.dar',23,EA)
            log(key+'.dsisr',24,dsisr,0x4e000000)
    test('tw',[x(4,31,3,3)],0x700,0x20000,0x1e0000)
    test('twi',[d(3,31,3,0)],0x700,0x20000,0x1e0000)
    test('invalid',[0],0x700,0x80000,0x1e0000)
    test('sc',[0x44000002],0xc00,after=4)
    test('fp-unavailable',[0xfc21102a],0x800)
    # A clean 64 KiB page table, with VSID 4 for segment 4.
    li(9,0x20000)
    li(8,0)
    li(10,16384)
    emit(spr(10,9,True))
    code.extend([d(36,8,9,0),d(14,9,9,4),d(16,16,0,-8),SYNC])
    li(8,0x20000)
    emit(spr(8,25,True))
    li(8,4)
    emit(x(210,8,4))
    li(8,0)
    for i in range(528,544,2):emit(spr(8,i,True))
    emit(ISYNC)
    li(9,EA)
    li(10,0x10)
    li(8,2)
    emit(spr(8,537,True))
    li(8,0x40000002)
    emit(spr(8,536,True))
    code.extend([SYNC,ISYNC,x(146,10),ISYNC,d(32,11,9,0)])
    real()
    log('dbat.alias',11,0x41433142)
    li(8,0)
    code.extend([spr(8,536,True),SYNC,x(306,0,0,9),SYNC,ISYNC])
    li(11,0x5a5aa5a5)
    for op,status in ((32,0x40000000),(36,0x42000000)):
        test('read' if op==32 else 'write',[x(146,10),ISYNC,d(op,11,9,0)],0x300,16,16,dsisr=status,delta=8)
        log('preserved.'+str(op),11,0x5a5aa5a5)
    li(8,0x20)
    test('isi',[spr(9,26,True),spr(8,27,True),RFI],0x400,0x40000020,0x40000020)
    # Positive to negative DEC transition, enabled only after the resume address is ready.
    emit(TB)
    log('tb.before',7)
    li(3,0x7fffffff)
    emit(spr(3,22,True))
    li(3,0xffffffff)
    li(4,0x8000)
    emit(d(14,25,0,0))
    li(29,pc()+24)
    code.extend([spr(3,22,True),x(146,4),ISYNC,0x48000000])
    log('dec.count',25,1)
    log('dec.vector',20,0x900)
    log('dec.srr1',22,0x8000,0x8000)
    # Two adjacent reads can share the same host clock quantum. Bound the wait.
    li(10,65536)
    code.extend([spr(10,9,True),d(16,16,0,0)])
    emit(TB)
    log('tb.after',7)
    if fe:
        # Separate, deliberately strict FE0=FE1=1 gate. 0/0 with VE enabled.
        li(3,0)
        code.extend([d(36,3,31,1024),d(36,3,31,1028)])
        li(4,0x2000)
        code.extend([x(146,4),ISYNC,d(50,0,31,1024),0xfdfe058e,0xff00004c])
        li(4,0x2900)
        code.extend([x(146,4),ISYNC])
        test('fe',[d(63,2,0,36)],0x700,0x100000,0x1e0000)
        li(4,0x2000)
        code.extend([x(146,4),ISYNC,0xfc20048e,d(54,1,31,1024),d(32,8,31,1028)])
        log('fe.fpscr',8,0x60200080,0x60200080)
        real()
    mark('end',0x454e4421)
    code.extend([SYNC,0x48000000])
    data=pack(code)
    hdr=struct.pack('>16sHHIIIIIHHHHHH',b'\x7fELF\1\2\1',2,20,1,ORIGIN,52,0,0,52,32,1,0,0,0)
    seg=pack([1,4096,ORIGIN,ORIGIN,len(data),len(data),5,4096])
    return (hdr+seg).ljust(4096,b'\0')+data,fields


def check(path,fields):
    with path.open('rb') as f:
        if path.stat().st_size!=4096:f.seek(RESULT)
        data=f.read(len(fields)*4)
    values=struct.unpack('>%dI'%len(fields),data)
    failed=0
    tb={}
    for (key,v,m),actual in zip(fields,values):
        tb[key]=actual
        ok=v is None or not ((actual^v)&m)
        print(key,'%08x'%actual,'INFO' if v is None else 'PASS' if ok else 'FAIL',sep='\t')
        failed+=not ok
    if not 0<((tb['tb.after']-tb['tb.before'])&0xffffffff)<0x80000000:
        print('tb.progress',0,'FAIL',sep='\t')
        failed+=1
    print('errors',failed,sep='\t')
    return int(bool(failed))


if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('action',choices=('build','check'))
    p.add_argument('file',type=Path)
    p.add_argument('--fe',action='store_true')
    a=p.parse_args()
    image,fields=build(a.fe)
    if a.action=='build':
        with a.file.open('xb') as f:f.write(image)
    else:raise SystemExit(check(a.file,fields))
