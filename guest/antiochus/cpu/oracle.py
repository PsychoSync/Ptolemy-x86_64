# SPDX-License-Identifier: GPL-2.0-or-later
"""Only checked fields are assertions. A matching pair is not itself a specification."""
import extended
import contextlib
import functools
import io
import re
import runpy
import struct
from capsule import MASK,pack


@functools.lru_cache(None)
def scalar(root):
    with contextlib.redirect_stdout(io.StringIO()),contextlib.redirect_stderr(io.StringIO()):
        return runpy.run_path(str(root/'tests/fp-oracle.py'))


def signed(x,n=32):
    return (x^(1<<(n-1)))-(1<<(n-1))


def rot(x,k,width=32):
    return ((x<<k)|(x>>(width-k)))&((1<<width)-1)


def vector(name,w,s):
    vd,va,vb,vc=[(w>>i)&31 for i in (21,16,11,6)]
    def vec(r):
        return pack(s[96+4*r:100+4*r])
    a,b,c=map(vec,(va,vb,vc))
    out={}
    def save(raw):
        for j,t in enumerate(struct.unpack('>4I',raw)): out[96+4*vd+j]=[t,MASK]
        return out
    if name.startswith(('vsplt','vmrg')):
        width={'b':1,'h':2,'w':4}[name[-1]]
        if name.startswith('vsplti'):
            el=(signed(va,5)&((1<<(width*8))-1)).to_bytes(width,'big')
            return save(el*(16//width))
        if name.startswith('vsplt'): return save(b[va*width:(va+1)*width]*(16//width))
        start=0 if name[4]=='h' else 8
        return save(b''.join(t[j:j+width] for j in range(start,start+8,width) for t in (a,b)))
    if name in ('vaddcuw','vsubcuw'):
        return save(pack([int(l+r>MASK if name=='vaddcuw' else l>=r)
                          for l,r in zip(struct.unpack('>4I',a),struct.unpack('>4I',b))]))
    if name.startswith(('vmule','vmulo')):
        width=1 if name[-1]=='b' else 2
        raw=bytearray()
        for j in range(width if name[4]=='o' else 0,16,width*2):
            u,v=[int.from_bytes(k[j:j+width],'big',signed=name[5]=='s') for k in (a,b)]
            raw.extend(((u*v)&((1<<(width*16))-1)).to_bytes(width*2,'big'))
        return save(raw)
    if name=='vperm': return save(bytes((a+b)[v&31] for v in c))
    if name=='vsel': return save(bytes((i&~k)|(j&k) for i,j,k in zip(a,b,c)))
    if name=='vsldoi': return save((a+b)[vc:vc+16])
    if name=='mfvscr': return save(bytes(12)+pack([s[235]]))
    if name=='mtvscr': return {235:[s[99+vb*4]&0x10001,MASK]}
    if name in ('vand','vandc','vor','vxor','vnor'):
        return save(bytes({'vand':i&j,'vandc':i&~j,'vor':i|j,'vxor':i^j,'vnor':255^(i|j)}[name] for i,j in zip(a,b)))
    if name in ('vsl','vsr','vslo','vsro'):
        n=(b[-1]&7) if len(name)==3 else (b[-1]&120)
        val=int.from_bytes(a,'big')
        return save(((val<<n if name.startswith('vsl') else val>>n)&((1<<128)-1)).to_bytes(16,'big'))
    m=re.fullmatch(r'v(add|sub|max|min|avg|cmpeq|cmpgt|rl|sl|sr|sra)(u|s)?([bhw])([ms]?)',name)
    if not m:
        ans=extended.vecint(name,a,b,c,s)
        if ans:
            raw,vs=ans
            out[235]=[vs,MASK]
            return save(raw)
        return out
    op,sign,lane,mode=m.groups()
    width={'b':8,'h':16,'w':32}[lane]
    step=width//8
    is_signed=sign=='s' or op=='sra'
    lo,hi=(-(1<<(width-1)),(1<<(width-1))-1) if is_signed else (0,(1<<width)-1)
    raw=bytearray()
    sat=False
    for start in range(0,16,step):
        u=int.from_bytes(a[start:start+step],'big',signed=is_signed)
        v=int.from_bytes(b[start:start+step],'big',signed=is_signed)
        shift=v&(width-1)
        val={'add':u+v,'sub':u-v,'max':max(u,v),'min':min(u,v),'avg':(u+v+1)//2,
             'cmpeq':-int(u==v),'cmpgt':-int(u>v),'rl':rot(u,shift,width),
             'sl':u<<shift,'sr':u>>shift,'sra':u>>shift}[op]
        if mode=='s':
            sat |= not lo<=val<=hi
            val=max(lo,min(hi,val))
        raw.extend((val&((1<<width)-1)).to_bytes(step,'big'))
    if mode=='s': out[235]=[s[235]|int(sat),MASK]
    if op.startswith('cmp') and w&1024: out[224]=[0x80 if min(raw)==255 else 0x20 if not any(raw) else 0,0xf0]
    return save(raw)


def expected(root,name,words,s,prop):
    w=words[0]
    if name=='stwcx.' and prop=='reservation':
        ix=236+s[28]//4
        cr=(s[224]&0x0fffffff)|0x20000000|((s[225]&0x80000000)>>3)
        out={i:[s[i],MASK] for i in (5,7,8,9,10,11,27,28,225,227,*range(236,300))}
        out.update({6:[s[ix],MASK],ix:[s[5],MASK],224:[cr,MASK]})
        return out
    mem=extended.memory(name,w,s)
    if mem is not None: return mem
    if prop=='sequence': return extended.sequence(name,words,s)
    if name.startswith('mtfs') or name=='mcrfs': return extended.control(name,w,s,scalar(root))
    if name.startswith('v') and (name.endswith('fp') or name.startswith(('vct','vcf','vrfi'))) and prop!='estimate':
        return extended.vecfloat(name,w,s,scalar(root))
    if prop=='implementation' and name in ('fneg','fmr','fabs','fnabs','fsel','fcmpu','fcmpo'):
        prop='defined'
    if prop.startswith('undefined') or prop in ('clock','estimate','implementation','reservation'): return {}
    if name.startswith('v') or name in ('mfvscr','mtvscr'):
        return vector(name,w,s)
    a,b=s[3],s[4]
    dst=(w>>21)&31
    cr=s[224]
    if name=='mtspr' and prop=='vrsave-live':
        out={5:[s[5],MASK],7:[s[5],MASK],8:[MASK,MASK],230:[MASK,MASK]}
        for i in range(96,224):
            live=(s[5]>>(31-(i-96)//4))&1
            out[i]=[s[i] if live else 0,MASK]
        return out
    if name in ('mfspr','mtspr'):
        idx={8:226,9:227,256:230}[(w>>16&31)|(w>>6&992)]
        return {dst:[s[idx],MASK]} if name=='mfspr' else {idx:[s[dst],MASK]}
    if name=='mffs': return {43:[s[229],MASK]}
    if name=='mtcrf':
        mask=sum(15<<(4*j) for j in range(8) if w&(1<<(12+j)))
        return {224:[cr&~mask|s[dst]&mask,MASK]}
    if name in ('mcrf','mcrxr'):
        shift=28-(w>>23&7)*4
        val=(s[225]>>28) if name=='mcrxr' else (cr>>(28-4*(w>>18&7))&15)
        out={224:[cr&~(15<<shift)|(val<<shift),MASK]}
        if name=='mcrxr': out[225]=[0,0xe0000000]
        return out
    if name.startswith('f') and name!='fr-control':
        fp=scalar(root)
        fa,fb,fc=[s[32+2*j]<<32|s[33+2*j] for j in (3,4,6)]
        flags=s[229]
        fmask=MASK
        if name in ('fneg','fmr','fabs','fnabs'):
            r={'fneg':fb^(1<<63),'fmr':fb,'fabs':fb&((1<<63)-1),'fnabs':fb|1<<63}[name]
        elif name=='frsp':
            try: r,flags,origin=fp['frsp'](flags,fb)
            except fp['Boundary']: return {}
            if origin!='isa': fmask ^= fp['FR']
        elif name.startswith('fctiw'):
            r,flags,_=fp['fctiw'](flags,fb,name.endswith('z'))
            if flags&fp['VXCVI']: return {229:[flags,fp['VXCVI']|fp['FX']|fp['VX']|fp['VXSNAN']]}
            out={43:[r&MASK,MASK],229:[flags,MASK^fp['FPRF']]}
            if w&1: out[224]=[(flags>>4)&0x0f000000,0x0f000000]
            return out
        elif name=='fsel':
            mag=fa&((1<<63)-1)
            r=fc if not mag or (not fa>>63 and mag<=0x7ff0000000000000) else fb
        elif name in ('fcmpo','fcmpu'):
            def key(v): return -(v&((1<<63)-1)) if v>>63 else v
            u,v=key(fa),key(fb)
            val=1 if max(abs(u),abs(v))>0x7ff0000000000000 else (8 if u<v else 4 if u>v else 2)
            shift=28-4*(w>>23&7)
            return {224:[val<<shift,15<<shift],229:[val<<12,0xf000]}
        else:
            try: r,flags,origin=fp['arith'](w>>1&31,w>>26==59,flags,fa,fb,fc)
            except fp['Boundary']: return {}
            if origin!='isa':
                # Reject non-single inputs to single arithmetic. Only FR is undefined on overflow.
                if w>>26==59:
                    op=w>>1&31
                    used=(fa,fc) if op==25 else (fa,fb,fc) if op>=28 else (fa,fb)
                    if not all(fp['is_single'](v) for v in used): return {}
                if not flags&fp['OX']: return {}
                fmask ^= fp['FR']
        if r is None: return {}
        out={42:[r>>32,MASK],43:[r&MASK,MASK],229:[flags,fmask]}
        if w&1: out[224]=[(flags>>4)&0x0f000000,0x0f000000]
        return out
    if name in ('b','bc','bclr','bcctr'):
        bo=w>>21&31
        bi=w>>16&31
        ctr=s[227]
        if name!='b' and not bo&4: ctr=(ctr-1)&MASK
        take=name=='b' or ((bo&4 or bool(ctr)!=bool(bo&2)) and
                (bo&16 or (cr>>(31-bi)&1)==(bo>>3&1)))
        return {5:[s[5] if take else 23,MASK],226:[4 if w&1 else s[226],MASK],227:[ctr,MASK]}
    if name=='lwarx': return {dst:[s[236+s[28]//4],MASK]}
    if name in ('lmw','stmw','lswi','lswx','stswi','stswx'):
        off=s[28]
        count=4*(32-dst) if name.endswith('mw') else (s[225]&127 if name.endswith('x') else ((w>>11&31) or 32))
        mem=bytearray(pack(s[236:]))
        regs=[(dst+j)%32 for j in range((count+3)//4)]
        if name[0]=='l':
            block=bytes(mem[off:off+count]).ljust(len(regs)*4,b'\0')
            return {k:[int.from_bytes(block[j*4:j*4+4],'big'),MASK] for j,k in enumerate(regs)}
        mem[off:off+count]=pack([s[k] for k in regs])[:count]
        return {236+j:[int.from_bytes(mem[j*4:j*4+4],'big'),MASK] for j in range(off//4,(off+count+3)//4)}
    if name.startswith('stve'):
        size={'b':1,'h':2,'w':4}[name[4]]
        off=s[28]&-size
        start=off&15
        mem=bytearray(pack(s[236:]))
        mem[off:off+size]=pack(s[96+4*dst:100+4*dst])[start:start+size]
        j=off//4
        return {236+j:[int.from_bytes(mem[j*4:j*4+4],'big'),MASK]}
    if name in ('lvsl','lvsr'):
        start=s[28]%16 if name=='lvsl' else 16-s[28]%16
        return {116+j:[v,MASK] for j,v in enumerate(struct.unpack('>4I',bytes(range(start,start+16))))}
    if name in ('lvx','lvxl','stvx','stvxl'):
        pos=236+4*(s[28]//16)
        l,r=(116,pos) if name[0]=='l' else (pos,116)
        return {l+j:[s[r+j],MASK] for j in range(4)}
    if name=='dcbz':
        return {236+s[28]//32*8+j:[0,MASK] for j in range(8)}
    m=re.fullmatch(r'(l|st)(bz|b|hz|ha|h|wz|w|wbr|hbr|fd|fiw)(u?)(x?)',name)
    if m:
        op,kind,update,_=m.groups()
        n={'b':1,'h':2,'w':4,'f':8}[kind[0]]
        if kind=='fiw': n=4
        start=s[28]
        order='little' if kind.endswith('br') else 'big'
        mem=bytearray(pack(s[236:]))
        out={27:[start,MASK]} if update else {}
        if op=='l':
            v=int.from_bytes(mem[start:start+n],order,signed=kind=='ha')
            if n==8: out.update({42:[v>>32,MASK],43:[v&MASK,MASK]})
            else: out[dst]=[v&MASK,MASK]
        else:
            v=s[42]<<32|s[43] if kind.startswith('f') else s[dst]
            mem[start:start+n]=(v&((1<<(n*8))-1)).to_bytes(n,order)
            for j in range(start//4,(start+n-1)//4+1):
                out[236+j]=[int.from_bytes(mem[j*4:j*4+4],'big'),MASK]
        return out
    if name=='mfcr': return {5:[cr,MASK]}
    if name.startswith('cr'):
        left=cr>>(31-(w>>16&31))&1
        right=cr>>(31-(w>>11&31))&1
        v={'crand':left&right,'cror':left|right,'crandc':left&~right,'crorc':left|~right,
           'crxor':left^right,'crnor':~(left|right),'crnand':~(left&right),'creqv':~(left^right)}[name]
        shift=31-dst
        return {224:[cr&~(1<<shift)|(v&1)<<shift,MASK]}
    if name in ('cmp','cmpi','cmpl','cmpli'):
        v=w&65535 if name.endswith('i') else b
        if 'l' not in name: a,v=signed(a),signed(v,16 if name.endswith('i') else 32)
        bits=(8 if a<v else 4 if a>v else 2)|(s[225]>>31)
        shift=28-(w>>23&7)*4
        return {224:[bits<<shift,15<<shift]}
    if name=='fr-control':
        return {229:[1<<18,1<<18],42:[0x3ff00000,MASK],43:[0x20000000,MASK]}
    if name=='long': return {5:[(s[5]+sum(o&65535 for o in words))&MASK,MASK]}
    rs=s[5]
    imm=w&65535
    x=s[225]
    ca=x>>29&1
    calc={'add':a+b,'addc':a+b,'adde':a+b+ca,'addme':a+MASK+ca,'addze':a+ca,
          'subf':b-a,'subfc':MASK-a+b+1,'subfe':MASK-a+b+ca,'subfze':MASK-a+ca,
          'subfme':MASK-a+MASK+ca,'subfic':MASK-a+(signed(imm,16)&MASK)+1,
          'addi':a+signed(imm,16),'addic':a+(signed(imm,16)&MASK),'addic.':a+(signed(imm,16)&MASK),
          'addis':a+(imm<<16),'mulli':a*signed(imm,16),'mullw':a*b,
          'mulhwu':a*b>>32,'mulhw':signed(a)*signed(b)>>32,'neg':-a}
    logical={'or':rs|b,'orc':rs|~b,'and':rs&b,'andc':rs&~b,'xor':rs^b,'eqv':~(rs^b),
             'nor':~(rs|b),'nand':~(rs&b),'extsb':signed(rs&255,8),'extsh':signed(rs&65535,16),
             'slw':rs<<(b&63),'srw':rs>>(b&63),'sraw':signed(rs)>>(b&63),'srawi':signed(rs)>>(w>>11&31),
             'cntlzw':32-rs.bit_length(),'ori':rs|imm,'oris':rs|imm<<16,'andi.':rs&imm,'andis.':rs&(imm<<16),
             'xori':rs^imm,'xoris':rs^imm<<16}
    if name in ('rlwinm','rlwnm','rlwimi'):
        mb,me=w>>6&31,w>>1&31
        mask=sum(1<<(31-i) for i in range(32) if (i-mb)%32<=(me-mb)%32)
        logical[name]=rot(rs,(b if name=='rlwnm' else w>>11)&31)&mask | (a&~mask if name=='rlwimi' else 0)
    def cr0(value,so):
        value=signed(value&MASK)
        return [((8 if value<0 else 4 if value>0 else 2)|so)<<28,0xf0000000]
    if name in logical:
        out={3:[logical[name]&MASK,MASK]}
        if name.endswith('.') or (w>>26 in (20,21,23,31) and w&1):
            out[224]=cr0(logical[name],x>>31)
        return out
    if name=='divwu': calc[name]=a//b
    if name=='divw': calc[name]=int(signed(a)/signed(b))
    if name not in calc: return {}
    v=calc[name]
    out={5:[v&MASK,MASK]}
    if name in ('addc','adde','addme','addze','subfc','subfe','subfze','subfme','addic','addic.','subfic'):
        out[225]=[(v>>32&1)<<29,1<<29]
    so=x>>31
    if w>>26==31 and w&1024 and name not in ('mulhw','mulhwu'):
        u,t=signed(a),signed(b)
        exact={'add':u+t,'adde':u+t+ca,'addc':u+t,'addme':u-1+ca,'addze':u+ca,
               'subf':t-u,'subfc':t-u,'subfe':t-u+ca-1,'subfme':-u-2+ca,'subfze':-u-1+ca,
               'neg':-u,'mullw':u*t,'divw':0,'divwu':0}[name]
        ov=int(not -(1<<31)<=exact<(1<<31))
        so|=ov
        val,mask=out.get(225,[0,0])
        out[225]=[val|(ov<<30)|(so<<31),mask|0xc0000000]
    if name=='addic.' or (w>>26==31 and w&1): out[224]=cr0(v,so)
    return out
