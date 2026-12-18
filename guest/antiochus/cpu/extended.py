# SPDX-License-Identifier: GPL-2.0-or-later
"""Additional Book I and AltiVec checks. No CPU implementation or recordings."""
from capsule import MASK, pack
import math
import struct


def sign(x,n=32):
    return x-(1<<n) if x>>(n-1) else x


def widen(v):
    if v&0x7f800000==0x7f800000:
        return (v>>31)<<63 | 0x7ff0000000000000 | (v&0x7fffff)<<29
    return struct.unpack('>Q',struct.pack('>d',struct.unpack('>f',pack([v]))[0]))[0]


def narrow(v):
    # stfs on a value representable in single, including non-quiet NaNs.
    if v&0x7ff0000000000000==0x7ff0000000000000:
        return (v>>63)<<31 | 0x7f800000 | (v>>29&0x7fffff)
    return struct.unpack('>I',struct.pack('>f',struct.unpack('>d',struct.pack('>Q',v))[0]))[0]


def memory(name,w,s):
    off=s[28]
    if name.startswith('lve'):
        width={'b':1,'h':2,'w':4}[name[3]]
        shift=8*(4-width-((off&3)&-width))
        return {116+(off&15)//4:[s[236+off//4],((1<<(8*width))-1)<<shift]}
    if name.startswith(('lfs','stfs')):
        d={27:[off,MASK]} if 'u' in name else {}
        if name.startswith('l'):
            v=widen(s[236+off//4])
            d.update({42:[v>>32,MASK],43:[v&MASK,MASK]})
        else:
            v=s[42]<<32|s[43]
            e=v>>52&2047
            if e==2047 or e>896 and e<1151 or not v&((1<<63)-1):
                d[236+off//4]=[((v>>63)<<31)|((v>>29)&0x3fffffff)|((e>>10)<<30),MASK]
            elif 874<=e<=896:
                d[236+off//4]=[(v>>63)<<31|(((v&((1<<52)-1))|(1<<52))>>(926-e)),MASK]
        return d
    if name in ('lswx','stswx') and not s[225]&127:
        return {j:[s[j],MASK] for j in (*range(32),*range(236,300))}
    if name in ('tw','twi','sync','eieio','isync','dcbst','dcbt','dcbf','dcbtst','icbi',
                'dst','dstt','dstst','dststt','dss','dssall'):
        # TO=0, barriers and hints have no GPR, CR, XER or data result.
        return {j:[s[j],MASK] for j in (*range(32),224,225,*range(236,300))}
    if name in ('mfspr','mtspr') and (w>>16&31)==1 and not w>>11&31:
        return {5:[s[225],0xe000007f]} if name=='mfspr' else {225:[s[5],0xe000007f]}
    return None


def sequence(name,ops,s):
    if name=='long': return {5:[(s[5]+sum(w&65535 for w in ops))&MASK,MASK]}
    if name=='rotate-chain':
        v=s[3]
        for w in ops:
            k=w>>11&31
            v=((v<<k)|(v>>(32-k)))&MASK
        return {5:[v,MASK]}
    if name=='cmp-branch':
        a,b=map(sign,s[3:5])
        cr=(8 if a<b else 4 if a>b else 2)<<28
        return {224:[cr,MASK],5:[s[5] if cr&(1<<(31-(ops[1]>>16&31))) else 23,MASK]}
    if name=='fpr-single-double':
        # The fixed inputs are -1/2 and +1, exact at each addition.
        a,b=[struct.unpack('>d',pack(s[k:k+2]))[0] for k in (38,40)]
        u,v=struct.unpack('>II',struct.pack('>d',a+4*b))
        return {42:[u,MASK],43:[v,MASK]}
    if name.startswith('vmx-'):
        m=s[236:240] if name=='vmx-mixed' else s[38:42] if name=='vmx-split' else s[108:110]+[s[4],s[111]]
        d={i+j:[v,MASK] for i in (116,236) for j,v in enumerate(m)}
        if name=='vmx-mixed':
            d[5]=[(s[3]+s[4])&MASK,MASK]
            for j,v in enumerate(m): d[120+j]=[v^s[108+j],MASK]
        return d
    return {}


def control(name,w,s,fp):
    f=s[229]
    cr=s[224]
    if name=='mcrfs':
        a,b=28-4*(w>>18&7),28-4*(w>>23&7)
        cr=(cr&~(15<<b))|((f>>a&15)<<b)
        f &= ~((fp['FX']|fp['EXC'])&(15<<a))
    elif name in ('mtfsb0','mtfsb1'):
        bit=1<<(31-(w>>21&31))
        if bit not in (fp['FEX'],fp['VX']):
            f=fp['raise_'](f,bit) if name.endswith('1') else f&~bit
    else:
        if name=='mtfsfi':
            k=28-4*(w>>23&7)
            mask,v=15<<k,(w>>12&15)<<k
        else:
            mask=sum(15<<(4*i) for i in range(8) if w>>(17+i)&1)
            v=s[41]
        mask &= ~(fp['FEX']|fp['VX'])
        f=f&~mask|v&mask
    f=fp['summ'](f)
    if w&1: cr=cr&~0xf000000|(f>>4&0xf000000)
    return {229:[f,MASK^0x800],224:[cr,MASK]}


def vecint(name,a,b,c,s):
    sat=False
    def clamp(v,width,signed):
        nonlocal sat
        n=1<<(width-int(signed))
        t=max(-n if signed else 0,min(n-1,v))
        sat |= t!=v
        return t
    def items(raw,step,signed):
        return [int.from_bytes(raw[j:j+step],'big',signed=signed) for j in range(0,16,step)]
    def result(v,width=32):
        mask=(1<<width)-1
        return b''.join((x&mask).to_bytes(width//8,'big') for x in v),s[235]|int(sat)
    if name=='vpkpx':
        return result([((x>>9)&0x7c00)|((x>>6)&0x3e0)|((x>>3)&31)|((x>>9)&0x8000)
                       for x in items(a,4,False)+items(b,4,False)],16)
    if name.startswith('vpk'):
        k=2 if name[4]=='h' else 4
        v=items(a,k,name[3]=='s')+items(b,k,name[3]=='s')
        if name[-1]=='s': v=[clamp(x,k*4,name[-2]=='s') for x in v]
        return result(v,k*4)
    if name.startswith('vupk'):
        k=1 if name[-1]=='b' else 2
        j=0 if name[4]=='h' else 8//k
        v=items(b,k,name[-2:]!='px')[j:j+8//k]
        if name.endswith('px'):
            v=[(0xff000000 if x&32768 else 0)|(x>>10&31)<<16|(x>>5&31)<<8|(x&31) for x in v]
        return result(v,k*16)
    if name in ('vmladduhm','vmhaddshs','vmhraddshs'):
        vals=zip(*(items(t,2,True) for t in (a,b,c)))
        if name=='vmladduhm': return result([i*j+k for i,j,k in vals],16)
        bias=16384 if name=='vmhraddshs' else 0
        return result([clamp(((i*j+bias)>>15)+k,16,True) for i,j,k in vals],16)
    if name.startswith('vmsum'):
        k=1 if 'b' in name else 2
        u=items(a,k,name[5] in 'ms')
        v=items(b,k,name[5]=='s')
        z=items(c,4,name[5] in 'ms')
        for i,(x,y) in enumerate(zip(u,v)): z[i*k//4]+=x*y
        if name.endswith('s'): z=[clamp(x,32,name[5]=='s') for x in z]
        return result(z)
    if name.startswith('vsum'):
        k={'b':1,'h':2,'w':4}[name[-2]]
        signed=name[-3]=='s'
        n=4 if name=='vsumsws' else 2 if name=='vsum2sws' else 1
        x=items(a,k,signed)
        y=items(b,4,signed)
        return result([clamp(y[i]+sum(x[(i+1-n)*4//k:(i+1)*4//k]),32,signed)
                       if (i+1)%n==0 else 0 for i in range(4)])
    return None

def vecfloat(name,w,s,fp):
    nj=s[235]>>16&1
    dst=w>>21&31
    out={}
    def flush(v):
        return v&0x80000000 if nj and not v&0x7f800000 else v
    def val(v): return struct.unpack('>f',pack([flush(v)]))[0]
    def bits(f): return struct.unpack('>I',struct.pack('>f',f))[0]
    sat=False
    lanes=[]
    for j in range(4):
        a,b,c=[s[96+4*i+j] for i in (3,4,6)]
        x,y,z=map(val,(a,b,c))
        scale=1<<(w>>16&31)
        if name.startswith('vcf'):
            v=bits((sign(b) if name=='vcfsx' else b)/scale)
        elif name.startswith('vct'):
            lo,hi=(-2147483648,2147483647) if name=='vctsxs' else (0,MASK)
            t=0 if math.isnan(y) else y if math.isinf(y) else int(y*scale)
            sat |= not lo<=t<=hi
            v=max(lo,min(hi,t))&MASK
        elif name.startswith('vcmp'):
            if name=='vcmpbfp':
                v=(int(not x<=y)<<31)|(int(not x>=-y)<<30)
            else:
                ok={'vcmpeqfp':x==y,'vcmpgtfp':x>y,'vcmpgefp':x>=y}[name]
                v=MASK if ok else 0
        elif name.startswith('vrfi'):
            if not math.isfinite(y): v=b|(0x400000 if math.isnan(y) else 0)
            else:
                f={'m':math.floor,'p':math.ceil,'z':math.trunc,'n':round}[name[-1]]
                v=bits(math.copysign(abs(f(y)),y))
        elif name in ('vmaxfp','vminfp'):
            if math.isnan(x) or math.isnan(y): continue
            if x==y==0: v=flush(a|b if name=='vminfp' else a&b)
            else: v=bits((max if name=='vmaxfp' else min)(x,y))
        else:
            op={'vmaddfp':29,'vnmsubfp':30,'vaddfp':21,'vsubfp':20}[name]

            try: r,_,_=fp['arith'](op,True,0,*(widen(flush(t)) for t in (a,b,c)))
            except fp['Boundary']: continue
            if fp['is_nan'](r):
                out[96+dst*4+j]=[0x7fc00000,0x7fc00000]
                continue
            v=flush(narrow(r))
        lanes.append(v)
        out[96+dst*4+j]=[v,MASK]
    if name.startswith('vct'): out[235]=[s[235]|int(sat),MASK]
    if name.startswith('vcmp') and w&1024:
        out[224]=[32 if not any(lanes) else 128 if name!='vcmpbfp' and all(lanes) else 0,240]
    return out
