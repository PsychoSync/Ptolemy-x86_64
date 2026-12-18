#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check packet identity, every resulting state and optional trusted assertions."""
from pathlib import Path
from collections import Counter,defaultdict
import argparse
import hashlib
import json
import struct
import sys
from capsule import BASE,STATE,pack
from image import put


def field(i):
    if i<32: return 'r%d'%i
    if i<96: return 'f%d.%s'%((i-32)//2,'lo' if i%2 else 'hi')
    if i<224: return 'v%d.%d'%((i-96)//4,i%4)
    if i>=236: return 'mem+%03x'%((i-236)*4)
    return ('cr','xer','lr','ctr','fs.pad','fpscr','vrsave','stack','vs0','vs1','vs2','vscr')[i-224]


def packet(folder):
    raw=(folder/'cases.bin').read_bytes()
    m=json.loads((folder/'cases.json').read_text())
    head=struct.unpack('>8I',raw[:32])
    if (len(m['initial'])!=STATE or not m['cases'] or len({c['id'] for c in m['cases']})!=len(m['cases']) or
        head[:4]!=(0x41435031,1,len(m['cases']),int(m['vmx'])) or
        head[7]*4!=len(raw) or hashlib.sha256(raw).hexdigest()!=m['sha256'] or
        hashlib.sha256(raw[:32]+raw[64:]).digest()!=raw[32:64]):
        raise ValueError('packet digest or header')
    offset=64+4*(head[4]+head[5])
    if raw[offset:offset+4*STATE]!=pack(m['initial']): raise ValueError('background')
    offset+=4*STATE
    for c in m['cases']:
        d=pack([len(c['words']),c['flags'],len(c['inputs'])]+c['words']+
               [n for i,v in c['inputs'].items() for n in (int(i),v)])
        if raw[offset:offset+len(d)]!=d: raise ValueError('case metadata')
        offset+=len(d)
    if offset!=len(raw): raise ValueError('trailing data')
    return m,raw


def states(path,raw):
    data=path.read_bytes()
    if len(data)<72 or data[-4:]!=b'AEND': raise EOFError(str(path))
    if raw[:64]!=data[:64] or len(data)%4: raise ValueError('result header')
    values=struct.unpack('>%dI'%(len(data)//4),data)
    if values[16]!=BASE: raise ValueError("unexpected slot address")
    i=17
    for k in range(values[2]):
        num,runs,ticks,fail,index,value,size=values[i:i+7]
        i+=7
        if (num!=k or runs!=values[6]+3 or fail>=runs or index>=STATE or
            (not fail and (index or value)) or size>STATE or i+2*size>=len(values)):
            raise ValueError('invalid case '+str(k))
        changes={}
        for _ in range(size):
            j,v=values[i:i+2];i+=2
            if j>=STATE or j in changes or j in (1,228,231): raise ValueError('invalid delta')
            changes[j]=v
        yield changes,fail,index,value,ticks
    if i!=len(values)-1: raise ValueError('invalid length')


def initial(m,c):
    s=m['initial'].copy()
    for k,v in c['inputs'].items(): s[int(k)]=v
    return s


def repro(dest,folder,m,case,words=None):
    dest.mkdir()
    words=case['words'] if words is None else words
    old=(folder/'cases.bin').read_bytes()
    h=list(struct.unpack('>8I',old[:32]))
    h[2]=1
    body=old[64:64+4*(h[4]+h[5]+STATE)]
    body+=pack([len(words),case['flags'],len(case['inputs'])]+words+
               [n for i,v in case['inputs'].items() for n in (int(i),v)])
    h[7]=16+len(body)//4
    raw=pack(h)+hashlib.sha256(pack(h)+body).digest()+body
    (dest/'cases.bin').write_bytes(raw)
    c=dict(case,words=words)
    if words!=case['words']: c['check']={}
    (dest/'cases.json').write_text(json.dumps(dict(m,cases=[c],sha256=hashlib.sha256(raw).hexdigest())))
    core=(folder/'antiochus-cpu').read_bytes()[4096:8192]
    put(dest/'antiochus-cpu',core,raw)
    (dest/'trace.txt').write_text('PT_STATS=1 PT_STATS_BLOCK=18002000\nPT_INTERP_RANGE=18002000-18004000\n'
            'PT_TRACE_RANGE=<resolved physical page>-<end> --trace <new file>\n')


def describe(c,jit,ref):
    ja,jf,ji,jv,_=jit
    ra,rf,ri,rv,_=ref
    diffs=[f'{field(i)}={ja.get(i,c[i]):08x}/{ra.get(i,c[i]):08x}' for i in sorted(ja.keys()|ra.keys())
           if ja.get(i,c[i])!=ra.get(i,c[i])]
    for who,n,k,v in (('jit',jf,ji,jv),('ref',rf,ri,rv)):
        if n: diffs.append(f'{who}@{n}.{field(k)}={v:08x}')
    return diffs


def audit(folder,jit,ref,dest,repeat=False):
    m,raw=packet(folder)
    dest.mkdir()
    rows=Counter()
    grouped=defaultdict(Counter)
    failures=[]
    with (dest/'result.tsv').open('w') as f:
        print('id\tgroup\tstatus\tkind\tleft_ticks\tright_ticks\tdifference',file=f)
        for i,(case,ja,ra) in enumerate(zip(m['cases'],states(jit,raw),states(ref,raw),strict=True)):
            start=initial(m,case)
            diffs=describe(start,ja,ra)
            status='DIFF-JIT' if ja[0]!=ra[0] or ja[1:4]!=ra[1:4] else (
                'INVALID' if ja[1] or ra[1] else ('PASS' if case['check'] else 'UNVERIFIED'))
            if repeat and status=='DIFF-JIT':
                status='INVALID'
                diffs.insert(0,'same-engine instability')
            for k,(v,mask) in case['check'].items():
                j=int(k)
                a=ja[0].get(j,start[j])
                if (a^v)&mask:
                    if status not in ('DIFF-JIT','INVALID'): status='FAIL'
                    diffs.append(f'{field(j)}={a:08x} expected={v:08x} mask={mask:08x}')
            if status in ('DIFF-JIT','FAIL','INVALID'):
                failures.append((i,case))
            rows[status]+=1
            grouped[case['group']][status]+=1
            print(case['id'],case['group'],status,case['kind'],ja[-1],ra[-1],','.join(diffs),sep='\t',file=f)
    result=dict(sha256=m['sha256'],seed=m['seed'],groups=grouped,counts=rows,
                comparison='repeat' if repeat else 'jit-versus-interpreter',
                left=hashlib.sha256(jit.read_bytes()).hexdigest(),
                right=hashlib.sha256(ref.read_bytes()).hexdigest())
    (dest/'summary.json').write_text(json.dumps(result,sort_keys=True,indent=2)+'\n')
    # Keep one replay per case, with the same initial state and positions.
    if failures:
        (dest/'repro').mkdir()
        for i,c in failures: repro(dest/'repro'/str(i),folder,m,c)
    print(dict(rows))
    return int(bool(failures))


if __name__=='__main__':
    p=argparse.ArgumentParser()
    for name in ('packet','jit','ref','new'): p.add_argument(name,type=Path)
    a=p.parse_args()
    try: sys.exit(audit(a.packet,a.jit,a.ref,a.new))
    except FileNotFoundError as e: print('MISSING',e);sys.exit(2)
    except EOFError as e: print('INTERRUPTED',e);sys.exit(2)
    except (ValueError,KeyError,IndexError,struct.error,OSError) as e: print('INVALID',e);sys.exit(2)
