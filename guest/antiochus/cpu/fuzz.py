#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Seeded campaigns and replay-based minimization on the host JIT fixture."""
import argparse,contextlib,json,os,subprocess,sys,tempfile,time
from pathlib import Path
from generate import build,ROOT
from image import put
from compare import packet,states,describe,initial,repro


def shrink(words,test):
    if not test(words): raise ValueError('not reproducible in isolation')
    n=2
    while len(words)>1:
        cut=(len(words)+n-1)//n
        for i in range(0,len(words),cut):
            trial=words[:i]+words[i+cut:]
            if trial and test(trial):
                words=trial
                n=max(2,n-1)
                break
        else:
            if n>=len(words): break
            n=min(len(words),2*n)
    return words


def run(stand,d,key):
    m,raw=packet(d)
    for mode in ('jit','ref'):
        env=dict(os.environ)
        for k in ('PT_CHECK','PT_INTERP_RANGE','PT_FP_FR','PT_STATS','PT_MAXBLK','PT_CPU_FAST'):env.pop(k,None)
        if mode=='ref': env['PT_INTERP_RANGE']='18002000-18004000'
        elif key: env['PT_FP_FR']='0'
        with (d/mode).open('xb') as f:
            p=subprocess.run([stand,d/'antiochus-cpu'],env=env,stdout=f,stderr=subprocess.PIPE,timeout=100,check=True)
        log=p.stderr.decode(errors='replace')
        (d/(mode+'.log')).write_text(log)
        if ('interpreter first user pc=18002000' in log)!=(mode=='ref'): raise ValueError('path witness')
        if mode=='ref':
            import re
            if sum(map(int,re.findall(r'interpreter range steps=(\d+)',log)))!=sum(
                    4*(len(c['words'])+1)+3 for c in m['cases']): raise ValueError('incomplete replay')
    for c,a,b in zip(m['cases'],states(d/'jit',raw),states(d/'ref',raw),strict=True):
        if a[1] or b[1]: raise ValueError('unstable case '+c['id'])
        if a[0]!=b[0]: return m,c,describe(initial(m,c),a,b)
    return None


def main():
    p=argparse.ArgumentParser()
    for x in ('stand','core','out'):p.add_argument(x,type=Path)
    p.add_argument('--seed',type=int,default=14122026)
    p.add_argument('--n',type=int,default=16384)
    p.add_argument('--seconds',type=int,default=540)
    p.add_argument('--g3',action='store_true')
    p.add_argument('--control',action='store_true')
    a=p.parse_args()
    if min(a.seconds,a.n)<1:p.error('positive budget and count required')
    start=time.monotonic()
    a.out.mkdir()
    total=i=0
    stand=a.stand.resolve()
    print('seed\tcases\tsha256\tcumulative_seconds\tstatus',flush=True)
    while total<a.n and time.monotonic()-start<a.seconds:
        seed=a.seed+i
        n=min(4096,a.n-total)
        with tempfile.TemporaryDirectory(dir=a.out) as tmp:
            d=Path(tmp)
            with contextlib.redirect_stdout(None): build(d,ROOT,not a.g3,seed,n)
            put(d/'antiochus-cpu',a.core.read_bytes(),(d/'cases.bin').read_bytes())
            result=run(stand,d,a.control)
            total+=n
            i+=1
            elapsed=time.monotonic()-start
            print(seed,n,packet(d)[0]['sha256'],round(elapsed,3),'DIFF-JIT' if result else 'AGREE',sep='\t',flush=True)
            if result:
                m,c,diff=result
                repro(a.out/'full',d,m,c)
                (a.out/'diff.json').write_text(json.dumps(dict(seed=seed,id=c['id'],fields=diff)))
                def test(words):
                    with tempfile.TemporaryDirectory(dir=tmp) as part:
                        t=Path(part)/'trial'
                        repro(t,d,m,c,words)
                        r=run(stand,t,a.control)
                        return r and r[2][0].split('=')[0]==diff[0].split('=')[0]
                tiny=shrink(c['words'],test)
                repro(a.out/'minimal',d,m,c,tiny)
                print('reduced',len(c['words']),len(tiny),diff[0])
                return 0 if a.control and len(tiny)<=8 else 1
    rate=total*3600/(time.monotonic()-start)
    print('sequences',total,'per_hour',int(rate))
    return int(a.control or total<a.n or rate<1000000)


if __name__=='__main__':sys.exit(main())
