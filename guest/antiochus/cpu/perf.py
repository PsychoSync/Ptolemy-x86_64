#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""G3/G4 timed pages. Each inner loop has one PC range and a fixed issue count."""
from capsule import d,x,move,spr,pack
from image import put
import argparse,collections,hashlib,json,math,re,statistics,struct
from pathlib import Path
BASE=0x18000000
MAGIC=0x41504631
COUNT=32768
REPEAT=7
V=0x10000000
def ops(vmx):
    kernels={
        'add':lambda r:x(266,r,r,3),
        'adde':lambda r:x(138,r,r,3),
        'divwu':lambda r:x(459,r,r,3),
        'rlwinm':lambda r:d(21,r,r,5<<11|62),
        'fadd':lambda r:d(63,r,r,3<<11|42),
        'fmul':lambda r:d(63,r,r,3<<6|50),
        'fmadd':lambda r:d(63,r,r,4<<11|3<<6|58),
        'fadds':lambda r:d(59,r,r,4<<11|42),
        'fmadds':lambda r:d(59,r,r,4<<11|3<<6|58),
        'fdiv':lambda r:d(63,r,r,3<<11|36),
    }
    if vmx:
        kernels.update({'vaddubm':lambda r:d(4,r,r,3<<11),
                        'vaddfp':lambda r:d(4,r,r,4<<11|10),
                        'vmaddfp':lambda r:d(4,r,r,4<<11|3<<6|46),
                        'vperm':lambda r:d(4,r,r,3<<11|4<<6|43)})
    for key,op in kernels.items():
        for lanes in (1,8):
            yield key+('-chain' if lanes==1 else '-wide'),[op(6+j%lanes) for j in range(16)]
    yield 'sync',[x(598,0)]*8
    yield 'lwz-stw',[w for j in range(8) for w in (d(32,6,27,4*j),d(36,6,27,64+j*4))]
    yield 'dcbz',[x(1014,0,0,27)]*4
    yield 'reservation',[x(20,6,0,27),x(150,6,0,27)|1]
    yield 'fres',[d(59,6,0,3<<11|48)]*8
    yield 'frsqrte',[d(63,6,0,3<<11|52)]*8

def emit(v,reg):return [d(15,reg,0,v>>16),d(24,reg,reg,v)]
def make(path,vmx):
    pages=[]
    code=[move(15,5),spr(14,8)]+emit(MAGIC,17)+[d(36,17,15,0),d(14,15,15,4)]
    if vmx:code+=emit(0xffffffff,17)+[spr(17,256,True)]
    for i,(name,body) in enumerate(ops(vmx)):
        addr=BASE+i*4096
        slot=[d(14,27,4,0),d(14,3,0,1)]
        slot+=emit(0x3f800000,18)+[d(36,18,27,128+j*4) for j in range(4)]
        slot+=emit(0x3d000000,18)+[d(36,18,27,144+j*4) for j in range(4)]
        slot+=[d(48,3,27,128),d(48,4,27,144)]
        for j in range(6,14):slot += [d(14,j,0,j),d(48,j,27,128)]
        if vmx:
            slot+=[d(14,18,0,128)]+[x(103,r,27,18) for r in (3,*range(6,14))]
            slot+=[d(14,18,0,144),x(103,4,27,18)]
        slot+=emit(COUNT,17)+[spr(17,9,True),0x4c00012c,x(371,19,12,8)]
        slot+=body+[d(16,16,0,-4*len(body)),0x4c00012c,x(371,20,12,8),x(40,20,19,20),0x4e800020]
        pages.append(pack(slot).ljust(4096,b'\0'))
        code+=emit(addr,21)+[d(14,22,0,REPEAT+1)]
        code+=emit(0x19001000,4)+[spr(21,9,True),0x4e800421,d(36,20,15,0),d(14,15,15,4),
                                 d(13,22,22,-1),d(16,4,2,-28)]
    code+=emit(0x41454e44,17)+[d(36,17,15,0),d(14,15,15,4),x(40,3,5,15),spr(14,8,True),0x4e800020]
    h=pack([MAGIC,len(pages),COUNT,int(vmx)]+[0]*4)
    put(path,pack(code),h+hashlib.sha256(h).digest())
    image=bytearray(path.read_bytes())
    at=image.index(b'__SLOTS')
    struct.pack_into('>5I',image,at+20,4096*len(pages),len(image),4096*len(pages),5,5)
    path.write_bytes(image+b''.join(pages))

def timings(body,vmx,hz):
    names=list(ops(vmx))
    if len(body)!=8+4*len(names)*(REPEAT+1) or body[:4]!=pack([MAGIC]) or body[-4:]!=b'AEND':
        raise ValueError('incorrect timed record length or profile')
    out={}
    for i,(name,ins) in enumerate(names):
        ticks=struct.unpack_from('>%dI'%(REPEAT+1),body,4+4*i*(REPEAT+1))
        if not min(ticks) or max(ticks)>=0x80000000:raise ValueError('timebase')
        ns=statistics.median(ticks[1:])*1e9/(hz*COUNT*len(ins))
        out[name]=dict(ns=ns,ticks=ticks)
    return out

def read(folder,vmx,hz):
    names=list(ops(vmx))
    out=timings((folder/'perf.bin').read_bytes(),vmx,hz)
    log=(folder/'console.txt').read_text(errors='replace')
    prof=(folder/'profile.txt').read_text(errors='replace')
    if not prof.startswith('session\t') or re.findall(r'^ac1-lost (\d+)',log,re.M)!=['0']:
        raise ValueError('missing profile or incomplete counters')
    counts=collections.defaultdict(collections.Counter)
    pcs=collections.defaultdict(collections.Counter)
    for pc,op,why,n in re.findall(r'^ac1-entry (\w+) (\w+) (\w+) (\d+)',log,re.M):
        j,off=divmod(int(pc,16)-BASE,4096)
        # Count only loop PCs, excluding timebase reads and setup.
        if 0<=j<len(names):
            begin=(0xc0 if vmx else 0x90)+4
            if begin<=off<begin+4*(len(names[j][1])+1):
                counts[j][pc+':'+op+':'+why]+=int(n)
    for pcnt,pc in re.findall(r'^pc\t\d+\t(\d+)\t(\w+)',prof.split('stalls\t')[0],re.M):
        pcs[(int(pc,16)-BASE)//4096][pc]+=int(pcnt)
    for i,(name,ins) in enumerate(names):
        out[name].update(roots=counts[i],pcs=pcs[i].most_common(10),
             per_M=sum(counts[i].values())*1e6/((REPEAT+1)*COUNT*(len(ins)+1)))
    return out
def review(folder,vmx,hz,mhz):
    if not all(math.isfinite(k) and k>0 for k in (hz,mhz)):raise ValueError('clock rates required')
    runs=[read(folder/r,vmx,hz) for r in ('A1','B1','B2','A2')]
    ref=folder/'ref'
    baseline=None
    if ref.exists():
        end=BASE+len(runs[0])*4096
        text=(ref/'console.txt').read_text(errors='replace')
        steps=sum(map(int,re.findall(r'interpreter range steps=(\d+)',text)))
        if f'interpreter pages {BASE:08x}-{end:08x} user only' not in text or steps<sum((len(body)+1)*COUNT*(REPEAT+1) for _,body in ops(vmx)):
            raise ValueError('interpreter comparison not witnessed')
        baseline=timings((ref/'perf.bin').read_bytes(),vmx,hz)
    rows={}
    for key in runs[0]:
        data=[r[key] for r in runs]
        a,b,c,d=[q['ns'] for q in data]
        ratio=math.sqrt((b/a)*(c/d))
        noise=abs(a-d)/min(a,d)
        rows[key]=dict(runs=data,cycles_nominal=math.sqrt(b*c)*mhz/1000,
            B_over_A=ratio,AA=noise,status='REGRESSION' if ratio>1.10 else 'NOISY' if noise>.03 else 'OK',
            B_over_interp=math.sqrt(b*c)/baseline[key]['ns'] if baseline else None,
            hot=max(data[j]['per_M'] for j in (1,2))>1000 or bool(baseline and math.sqrt(b*c)>baseline[key]['ns']))
    print(json.dumps(dict(rows=rows,geomean=statistics.geometric_mean(v['B_over_A'] for v in rows.values())),indent=2))
    return int(any(v['status']!='OK' or (v['B_over_interp'] or 0)>1 for v in rows.values()))

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('op',choices=('build','review'))
    p.add_argument('file',type=Path)
    p.add_argument('--g3',action='store_true')
    p.add_argument('--tb',type=float,default=0)
    p.add_argument('--mhz',type=float,default=0)
    a=p.parse_args()
    if a.op=='build':make(a.file,not a.g3)
    else:raise SystemExit(review(a.file,not a.g3,a.tb,a.mhz))
