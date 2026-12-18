# SPDX-License-Identifier: GPL-2.0-or-later
"""Recompute Pharos coverage, frame markers and pacing independently."""
from collections import Counter

W, H = 640, 400


def pixel_error(a,b):
    if len(a)!=W*H*3 or len(b)!=len(a):
        raise ValueError('invalid scene size')
    if a==b:
        return (0,0,0,0,0)
    def near(p, frame, x, y):
        for v in range(max(y-1,0),min(y+2,H)):
            for u in range(max(x-1,0),min(x+2,W)):
                j = 3*(v*W+u)
                if all(abs(p[k]-frame[j+k])<=14 for k in range(3)):
                    return True
        return False

    raw = peak = marker = 0
    cells = Counter()
    for i in range(0,len(a),3):
        e = max(abs(a[i]-b[i]),abs(a[i+1]-b[i+1]),abs(a[i+2]-b[i+2]))
        peak = max(peak,e)
        if e<=14:
            continue
        raw += 1
        y,x = divmod(i//3,W)
        if y==H-10 and x in range(254,394,7):
            marker += 1
        if not near(a[i:i+3],b,x,y) or not near(b[i:i+3],a,x,y):
            cells[(x//16,y//16)] += 1
    return raw,sum(cells.values()),peak,max(cells.values(),default=0),marker


def corrupt(result):
    raw,bad,_,block,marker = result
    return bool(marker or block>=32 or bad>W*H//200 or raw>W*H//16)


def timing(samples):
    if len(samples)!=72 or any(not 0<us<=20000000 or not 0<=cpu<=us for us,cpu in samples):
        raise ValueError('invalid frame clock')
    t = [us for us,cpu in samples]
    ordered = sorted(t)
    mid = ordered[35]
    limit = max(50000,mid*5//2)
    return dict(frames=72,fps100=7200000000//sum(t),p50us=mid,p95us=ordered[68],maxus=max(t),
                worst=t.index(max(t)),stalls=sum(x>limit for x in t))


def validate(folder,n,status,values,samples,checks,load,keys):
    summary = timing(samples)
    if len(checks)!=3 or int(values['tris'])<=0:
        raise ValueError('incomplete scene')
    visual = 0
    for i,row in enumerate(checks):
        if (int(row['key']),int(row['frame']))!=(i,keys[i]) or int(row['tris'])<=0:
            raise ValueError('invalid check frame')
        a = load(folder,n,f'{i}-a',row['rgb'])
        k = load(folder,n,f'{i}-k',row['kat'])
        metrics = pixel_error(a,k)
        if metrics!=tuple(int(row[x]) for x in ('raw','bad','max','block','marker')):
            raise ValueError('inconsistent scene metrics')
        visual += corrupt(metrics)
    summary['visual'] = visual
    if any(int(values[k])!=v for k,v in summary.items()):
        raise ValueError('inconsistent timing or artifact counters')
    if status!=('FAIL' if visual or summary['stalls'] or int(values['timeout']) else 'pass'):
        raise ValueError('invalid scene verdict')
    print(folder,n,'fps',summary['fps100']/100,'median_us',summary['p50us'],'p95_us',summary['p95us'],
          'worst',summary['worst'],'stalls',summary['stalls'],'visual',visual,
          'unmatched',sum(int(v['bad']) for v in checks))
