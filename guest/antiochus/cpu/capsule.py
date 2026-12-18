# SPDX-License-Identifier: GPL-2.0-or-later
"""PowerPC 32-bit slot. r1 stays live. The caller frame is separate from the case."""
import struct

BASE = 0x18000000
DATA = 0x6f80
STATE = 300
NOP = 0x60000000
MASK = 0xffffffff


def pack(words):
    return struct.pack('>%dI' % len(words), *(x & MASK for x in words))


def d(op,t,a,b):
    return op<<26 | t<<21 | a<<16 | b&65535


def x(xo,t,a=0,b=0):
    return d(31,t,a,b<<11 | xo<<1)


def spr(t,id,put=False):
    return x(467 if put else 339,t,id&31,id>>5)


def move(t,a):
    return x(444,a,t,a)


def capsule(vmx):
    # Save the complete caller in a 1024-byte, ABI-aligned frame. r3 points to the live state.
    save = [d(37,1,1,-1024)]
    restore = []
    for reg in range(32):
        if reg!=1:
            save.append(d(36,reg,1,32+4*reg))
            restore.append(d(32,reg,1,32+4*reg))
    def special(base,offset,load):
        a=[]
        for i,op in enumerate((0,1,8,9)):
            at=offset+896+i*4
            if load:
                a += [d(32,0,base,at),spr(0,op,True) if op else 0x7c0ff120]
            else:
                a += [spr(0,op) if op else x(19,0),d(36,0,base,at)]
        if load:
            a += [d(50,0,base,offset+912),0xfdfe058e]
        else:
            a += [0xfc00048e,d(54,0,base,offset+912)]
        if vmx:
            a += [d(14,0,0,offset+928)]
            if load:
                a += [x(103,0,base,0),0x10000644]
            else:
                a += [0x10000604,x(231,0,base,0)]
        return a
    def fpvec(base,offset,load):
        a=[d(50 if load else 54,i,base,offset+128+i*8) for i in range(32)]
        if vmx:
            for i in range(32):
                a += [d(14,0,0,offset+384+i*16),x(103 if load else 231,i,base,0)]
        return a
    if vmx:
        save += [spr(0,256),d(36,0,1,952),d(14,0,0,-1),spr(0,256,True)]
    save += fpvec(1,32,False)+special(1,32,False)
    save += special(3,0,True)+fpvec(3,0,True)
    save += [d(32,i,3,i*4) for i in range(32) if i not in (1,3)]+[d(32,3,3,12)]
    # Relative branch follows the last load. All test exits jump to post.
    post = [d(36,31,1,1000),d(32,31,1,44)]
    post += [d(36,i,31,i*4) for i in range(31)]
    post += [d(32,0,1,1000),d(36,0,31,124)]
    post += fpvec(31,0,False)+special(31,0,False)
    if vmx:
        post += [spr(0,256),d(36,0,31,920),d(14,0,0,-1),spr(0,256,True)]
    # r1 must equal the back chain minus frame size. Reject any mismatch in the runner.
    post += [d(32,0,1,0),d(14,2,1,1024),x(316,0,0,2),d(36,0,31,924)]
    post += special(1,32,True)+fpvec(1,32,True)
    if vmx:
        post += [d(32,0,1,952),spr(0,256,True)]
    post += restore+[d(14,1,1,1024),0x4e800020]
    assert len(save)<1024 and len(post)<1024
    return save,post
