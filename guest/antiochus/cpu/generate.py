#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build reproducible, private PowerPC conformance packets. No guest runs."""
import argparse
import hashlib
import json
import random
import re
import struct
from pathlib import Path
from capsule import d,x,spr,NOP,MASK,pack,STATE,capsule
from oracle import expected

ROOT=Path(__file__).resolve().parents[3]
SUP=set('rfi mfmsr mtmsr mtsr mtsrin tlbie tlbia dcbi tlbsync mfsr mfsrin tlbld tlbli'.split())
DEFER={'sc':'OS service, not a deterministic arithmetic operation',
       'fsqrt':'optional, possible program trap on target G4',
       'fsqrts':'optional, possible program trap on target G4',
       'mtocrf':'optional encoding, availability not established'}
STREAM=set('dst dstt dstst dststt dss dssall dcba'.split())
CACHE=set('dcba dcbst dcbt dcbtst dcbz dcbf icbi'.split())
INT=[0,1,MASK,2,0x7fffffff,0x80000000,0x80000001,0xffff,0x10000,0x55555555,0xaaaaaaaa,31,32,63,0x10001,0x40000000]
FP=[0,1<<63,1,0x8000000000000001,0x0010000000000000,0x7fefffffffffffff,0x7ff0000000000000,
    0xfff0000000000000,0x7ff8123456789abc,0x7ff0123456789abc,0x3ff0000000000000,0xbff0000000000000,
    0x3ff8000000000000,0xbfe0000000000000,0x36a0000000000000,0x3ff0000018000000,
    0x47efffffe0000000,0x3ff0000010000000,0x3ff0000000000001,0x4008000000000000,
    0x41dfffffffe00000,0xc1e0000000000000,0x4004000000000000,0xc004000000000000]
VF=[0,1<<31,1,0x80000001,0x00800000,0x7f7fffff,0x7f800000,0xff800000,0x7fc12345,
    0x7f812345,0x3f800000,0xbf800000,0x3fc00000,0xbf000000,0x3f000000,0x40400000]
FIELDS={'S':16,'D':21,'A':16,'Z':16,'B':11,'F':21,'f':16,'g':11,'h':6,'V':21,'W':16,'X':11,'Y':6,
        'p':21,'q':16,'r':11,'s':6,'t':1,'c':23,'N':23,'e':18,'L':21,'k':12,'K':17,'I':12,
        'n':6,'E':21,'4':16,'3':16,'2':16,'i':0,'u':0,'m':0,'P':11}


def catalog(root):
    text=(root/'src/disppc.c').read_text()
    table=text.split('/* Integer, by primary opcode. */')[1].split('};')[0]
    entries=re.findall(r'\{([^{}]+?),\s*"([^"]+)",\s*"([^"]*)"\}',table)
    result={}
    for expr,tag,fmt in entries:
        name=tag.rstrip('?*!&^+')
        def fixed(term):
            vals=[int(t,0) for t in re.findall(r'0x[\da-f]+|\d+',term)]
            if term.startswith('OP('): return vals[0]<<26
            if term.startswith('X('): return vals[0]<<26 | vals[1]<<1
            if term.startswith('VX('): return 4<<26 | vals[0]
            if '<<' in term: return vals[0]<<vals[1]
            return vals[0]
        word=0
        for t in expr.split('|'): word |= fixed(t.strip())
        if name in result: raise ValueError(tag)
        result[name]=(word,tag,fmt.replace(',',''))
    if len(result)<300 or len(entries)!=table.count('{"')+len(re.findall(r'\{[^{}]*"',table)):
        raise ValueError('disassembler table changed')
    return result


def vmx(name):
    return name.startswith(('v','lv','stv')) or name in STREAM or name in ('mfvscr','mtvscr')


def family(name):
    if vmx(name): return 'vmx'
    if name in ('b','bc','bclr','bcctr'): return 'branch'
    if name.startswith(('f','mtfs','mffs','mcrfs')): return 'fp'
    if name.startswith(('l','st','dc','icbi')): return 'memory'
    if name.startswith(('cr','mc','mt','mf','cmp')): return 'state'
    return 'integer'


def halves(s,f,b):
    s[32+2*f:34+2*f]=[b>>32,b&MASK]


def base_state():
    s=[0]*STATE
    for i in range(32):
        if i!=1: s[i]=0x52470000+i
        halves(s,i,FP[10+i%4])
        s[96+4*i:100+4*i]=[0x01010101*((i+j)&255) for j in range(4)]
    s[27]=0
    s[230]=MASK
    for i in range(64): s[236+i]=(0x01234567+0x9e3779b9*i)&MASK
    return s


def one(name,row,i,vec):
    word,tag,fmt=row
    flags=0
    s=base_state()
    kind=family(name)
    a,b=INT[i%16],INT[(i*7+1)%16]
    s[3:7]=[a,b,INT[(i+7)%16],INT[(i+3)%16]]
    s[224:228]=[(0xa55a30cf^(i*0x2468ace1))&MASK,(i%8)<<29,0x52400000,1+i%3]
    s[229]=i%4
    if vec: s[235]=(i&1)<<16 | (i>>2)&1
    bits=dict(D=5,A=3,Z=3,B=4,F=5,f=3,g=4,h=6,V=5,W=3,X=4,Y=6,
              p=i%32,q=(i*3+5)%32,r=(i*7+3)%32,s=i%32,t=(31-i*7)%32,c=i%8,N=i%8,e=(i+5)%8,L=0,
              k=(i*17)&255,K=i&255,I=(7*i+3)%16,n=i%16,E=i%4,S=i%32,i=b&65535,u=b&65535)
    bits.update({'2':i%4,'3':i%8,'4':i%16})
    if '?' in tag: word|=i&1
    if '*' in tag: word|=(i&2)<<9
    if '!' in tag: word|=(i&1)<<10
    prop='defined'
    if kind=='branch':
        # Conditional fall-through changes r5. Targets always stay in this slot.
        if name=='b':
            w=word | 8
        else:
            bo=(i//32)%32
            if name=='bcctr': bo=4|(bo&3)|((bo&12)<<1)
            w=word | bo<<21 | (i%32)<<16 | (8 if name=='bc' else 0)
            if name=='bclr': flags|=1; s[226]=8
            if name=='bcctr': flags|=2; s[227]=8
        if (i^(i>>5))&1:
            w|=1
            flags|=1
            if name!='bclr': s[226]=8
        return [w,d(14,5,0,23),NOP],s,flags,prop
    if kind=='fp':
        j=i//4 if name.startswith('f') else i
        if name.startswith('f') and '?' in tag: word=(word&~1)|((i//4+i//96)&1)
        for f,k in ((3,7*j+2),(4,j),(6,j+9)):
            halves(s,f,FP[k%len(FP)])
        if name.startswith('f') and i>=4*len(FP):
            s[229]|=4
            prop='implementation'
        if name in ('fres','frsqrte'):
            prop='estimate'
            if i>=96: halves(s,4,0x3fe0000000000000+((i-96)<<45))
        if name in ('mtfsfi','mtfsb1','mtfsb0','mtfsf'):
            # Do not enable floating-point traps in the regular suite.
            bits['p']=i%24
            if bits['N']>=6: bits['I']=0
            halves(s,4,(0x89abcdef00000000 | ((i*0xacdf25)&0xfffff000) | (i&3)))
    if name.startswith('v'):
        floating=name.endswith('fp') or name.startswith(('vrfi','vct','vcf'))
        for r in (3,4,6):
            for j in range(4):
                v=VF[(i//2+j+r)%16] if floating else INT[(i+j+r)%16]
                s[96+4*r+j]=v
        if name in ('vrsqrtefp','vrefp','vexptefp','vlogefp'):
            prop='estimate'
            if i>=32: s[112:116]=[0x3f000000+((i-32)*4+j)*65536 for j in range(4)]
        if name in ('vsl','vsr'):
            if i%2: s[112:116]=[0x01010101*(i%8)]*4
            else: prop='undefined-shift'
        if name in ('vsel','vperm','vsldoi','vmaddfp','vnmsubfp'):
            bits['V']=[3,4,6,5][i%4]
        if name in ('vnmsubfp','vmaddfp') and i<4:
            s[108:112]=s[120:124]=[0x3f800000]*4
            s[112:116]=[0x3f800000 if name=='vnmsubfp' else 0xbf800000]*4
    if name=='mtvscr': s[115]=s[235]^0x10001
    if kind=='memory' or name.startswith(('lv','stv','dst')):
        off=[0,1,2,3,7,8,15,16,31,32,63,87,95,99,116,121,125,126,127,128,129,131,135,143][i%24]
        if name.startswith(('lv','stv')): off=i%16 + (112 if i>=16 else 0)
        if name in ('lmw','stmw','lwarx','stwcx.') or name.startswith(('lf','stf')): off&=~7
        if name in ('lmw','stmw'): bits['D']=28+i%4
        if name in ('lswi','stswi','lswx','stswx'):
            bits['D']=30
            bits['r']=i%32
            if name in ('lswx','stswx'): s[225]|=[0,1,2,3,4,7,8,9,12,15,16,17,31,32,63,96][i%16]
            count=(s[225]&127) if name.endswith('x') else (bits['r'] or 32)
            if count>12: bits['D']=2
            if count>96: raise ValueError('string size')
        if name.startswith(('stf','lf')):
            halves(s,5,FP[i%len(FP)])
            halves0=FP[i%len(FP)]
            s[236+off//4:238+off//4]=[halves0>>32,halves0&MASK]
        if name in ('lswi','stswi'): off=0
        s[28]=off
        bits.update(A=27,Z=27,B=28,m=27<<16|off)
        if name.startswith('lve'): prop='undefined-lanes'
        if name=='dcba': prop='implementation'
        if name=='stwcx.':
            # A lost reservation is legal. Accumulate any CR or memory error before retrying.
            s[7]=s[8]=s[10]=0
            s[9]=s[227]=16
            s[11]=(s[224]&0x0fffffff)|((s[225]>>31)<<28)
            code=[x(20,6,27,28),word|5<<21|27<<16|28<<11,0,
                  x(19,10),x(316,10,10,11),x(444,8,8,10),  # mfcr, xor, or
                  x(23,7,27,28),x(316,7,7,6),x(444,8,8,7)]  # lwzx, xor, or
            code.append(d(16,16,0,-4*len(code)))  # bdnz retry
            code[2]=d(16,12,2,4*(len(code)-2))  # beq done
            code.append(spr(9,9,True))  # restore CTR for the state comparison
            return code,s,flags,'reservation'
    if name in ('mfspr','mtspr'):
        sp=[1,8,9,256 if vec else 1][i%4]
        bits['P']=(sp&31)<<5 | (sp>>5)
        if sp==1:
            s[225]|=(i*23&127)|((i*13&255)<<8)
            prop='implementation'
        if name=='mtspr' and sp==256:
            # Observe VRSAVE before restoring it. OS context switches can discard unmarked VRs.
            s[8]=MASK
            code=[spr(5,256,True),spr(7,256),spr(8,256,True)]
            for reg in range(32):
                if not s[5] & (0x80000000>>reg):
                    code.append(4<<26|reg<<21|reg<<16|reg<<11|0x4c4)  # vxor vD,vD,vD
            return code,s,flags,'vrsave-live'
    if name in ('mftb','mftbu'): flags|=4; prop='clock'
    if name in ('tw','twi'): bits['p']=0
    if name.startswith('divw'):
        if i in (0,1,16,17): s[3:5]=[0x80000000,0 if i%2==0 else MASK]
        if s[4]==0 or (name=='divw' and s[3:5]==[0x80000000,MASK]): prop='undefined-quotient'
    for c in fmt: word|=bits[c]<<FIELDS[c]
    return [word],s,flags,prop


def sequences():
    for i in range(16):
        s=base_state()
        s[3:5]=[INT[i],INT[(i+1)%16]]
        s[229]=i%4
        yield 'cmp-branch',[x(0,0,3,4),d(16,12,i%4,8),d(14,5,0,23),NOP],s
        yield 'rotate-chain',[d(21,3 if k==0 else 5,5,((i+k)%32)<<11|62) for k in range(4)],s
        yield 'long',[d(14,5,5,k^i) for k in range(137)],s
        yield 'fpr-single-double',[d(op,5,3,4<<11|42|((i+k)&1)) if k==0 else d(op,5,5,4<<11|42|((i+k)&1))
                                    for k,op in enumerate((59,59,63,59))],s
        yield 'vmx-mixed',[x(103,5,0,27),d(63,5,3,4<<11|43),x(266,5,3,4),d(4,6,5,3<<11|1220)],s
        yield 'vmx-forward',[x(231,3,0,27),d(36,4,27,8),x(103,5,0,27)],s
        yield 'vmx-split',[d(54,3,27,0),d(54,4,27,8),x(103,5,0,27)],s
        # x0 = fres(b), x1 = x0 * (2 - b*x0).
        halves(s,4,0x4000000000000000+i*(1<<48))
        halves(s,6,0x4000000000000000)
        yield 'newton',[d(59,5,0,4<<11|48),d(59,7,4,6<<11|5<<6|60),d(59,5,5,7<<6|50)],s


def counts(name):
    if name=='mtfsf': return 256
    if name in ('bc','bclr','bcctr'): return 1024 if name!='bcctr' else 512
    if name in ('fres','frsqrte'): return 224
    if name.startswith('f'): return 192
    if name.startswith(('lv','stv','v')): return 64 if name.endswith('fp') else 32
    return 32


def corpus(table,vec,seed,fuzz):
    if fuzz:
        rng=random.Random(seed)
        safe='add subf and xor orc eqv divwu mullw cntlzw neg adde rlwinm slw srawi fadd fmul fdiv fsub fmadd frsp'.split()
        if vec: safe+=' vsel vor vperm vxor vaddubm vaddsbs vaddfp vnmsubfp'.split()
        pool={n:[one(n,table[n],j,vec)[0][0] for j in range(32)] for n in safe}
        for i in range(fuzz):
            s=base_state()
            s[3:7]=[rng.getrandbits(32) for _ in range(4)]
            s[224]=rng.getrandbits(32)
            s[229]=i%4
            for j in range(3,7):
                halves(s,j,rng.choice(FP))
                if vec: s[96+j*4:100+j*4]=[rng.getrandbits(32) for _ in range(4)]
            words=[]
            for _ in range(rng.randrange(5,65)):
                name=rng.choice(safe)
                w=pool[name][rng.randrange(32)]
                for c in table[name][2]:
                    if c in 'DABFfghVWXY':
                        k=FIELDS[c]
                        w=(w&~(31<<k))|rng.randrange(3,7)<<k
                words.append(w)
            yield 'fuzz',i,words,s,0,'sequence'
        return
    for name,row in table.items():
        if name in SUP or name in DEFER or (not vec and vmx(name)): continue
        for i in range(counts(name)):
            yield name,i,*one(name,row,i,vec)
    for i,(name,w,s) in enumerate(sequences()):
        if not vec and name.startswith('vmx'): continue
        yield name,i//8,w,s.copy(),0,'sequence'
    # Force an inexact result which rounds away from zero (FR=1).
    for i in range(16):
        s=base_state()
        halves(s,4,0x3ff0000018000000+i)
        yield 'fr-control',i,[d(63,5,0,4<<11|24|(i&1))],s,0,'defined'


def assist_cases(cat):
    # Orthogonal inputs. Change a different lane from the one that saturates.
    for name in ('vctuxs','vctsxs'):
        i=0
        for nj in (0,1):
            for sat in (0,1):
                for n in (0,11,26,31):
                    for lane in range(4):
                        for tiny in (0,1,0x807fffff,0x00800000):
                            for high in (0x5d800000,0xdd800000):
                                s=base_state()
                                s[235]=(nj<<16)|sat
                                s[112:116]=[0x3e800000]*4
                                s[112+lane]=tiny
                                s[112+(lane+1)%4]=high
                                w=cat[name][0] | 5<<21 | n<<16 | 4<<11
                                yield name,i,[w],s,0,'assist'
                                i+=1


def assist_check(name,w,s):
    n=(w>>16)&31
    signed=name=='vctsxs'
    expected={235:(s[235]|1,0x10001)}
    for lane,x in enumerate(s[112:116]):
        v=(1<<n)//4 if x==0x3e800000 else 0
        if x==0x5d800000:v=0x7fffffff if signed else MASK
        if x==0xdd800000:v=0x80000000 if signed else 0
        expected[116+lane]=(v,MASK)
    return expected


def build(out,root,vec,seed,fuzz,selected=None,assist=False):
    out.mkdir(parents=True,exist_ok=True)
    if any(out.iterdir()): raise ValueError('output directory is not empty')
    cat=catalog(root)
    pre,post=capsule(vec)
    background=base_state()
    body=bytearray(pack(pre+post+background))
    cases=[]
    for name,i,words,s,flags,prop in (assist_cases(cat) if assist else corpus(cat,vec,seed,fuzz)):
        label=f'{name}:{i}'
        if selected and label!=selected: continue
        if not vec:
            for w in words:
                if w>>26==4 or (w>>26==31 and (w>>1&1023) in (6,7,38,39,71,103,135,167,199,231,342,359,374,487,758,822)):
                    raise ValueError('vector encoding in G3 profile')
        group=family(name) if name in cat else 'sequence'
        changes={j:v for j,v in enumerate(s) if v!=background[j]}
        body.extend(pack([len(words),flags,len(changes)]+words+[x for kv in changes.items() for x in kv]))
        oracle=assist_check(name,words[0],s) if assist else expected(root,name,words,s,prop)
        cases.append(dict(id=label,group=group,words=words,flags=flags,kind=prop,
                          inputs=changes,check=oracle))
        if selected: break
    if not cases: raise ValueError('empty selection')
    head=pack([0x41435031,1,len(cases),int(vec),len(pre),len(post),1 if fuzz else 64,16+len(body)//4])
    blob=head+hashlib.sha256(head+body).digest()+body
    (out/'cases.bin').write_bytes(blob)
    meta=dict(seed=seed,vmx=vec,sha256=hashlib.sha256(blob).hexdigest(),fuzz=fuzz,
              initial=background,cases=cases)
    (out/'cases.json').write_text(json.dumps(meta,separators=(',',':'))+'\n')
    print(len(cases),len(blob),meta['sha256'])
    names={name:0 for name in cat if name not in SUP and (vec or not vmx(name))}
    for case in cases:
        k=case['id'].split(':')[0]
        if k in names: names[k]+=1
    if not selected and not fuzz:
        with (out/'coverage.tsv').open('w') as f:
            print('mnemonic','count','note',sep='\t',file=f)
            for name,n in names.items(): print(name,n,DEFER.get(name,'-'),sep='\t',file=f)
        print('canonical coverage >=16',sum(n>=16 for n in names.values()),'/',len(names))


if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('out',type=Path)
    p.add_argument('--root',type=Path,default=ROOT)
    p.add_argument('--g3',action='store_true')
    p.add_argument('--seed',type=int,default=13122026)
    p.add_argument('--fuzz',type=int,default=0)
    p.add_argument('--case')
    p.add_argument('--assist',action='store_true')
    a=p.parse_args()
    if a.assist and (a.g3 or a.fuzz):p.error('assist requires a fixed G4 packet')
    build(a.out,a.root,not a.g3,a.seed,a.fuzz,a.case,a.assist)
