#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Enumerate release hardware and audit saved runs. Never launch a guest."""
import argparse
from contextlib import redirect_stdout
import io
from pathlib import Path
import re
import sys
import struct
import zlib
from collections import Counter
from compare import read, fields, metrics, image
from witness import verify

PVR = {'750':'00080301','7400':'000c0209','7455':'80010303','7447a':'80030102','dual':'80030102'}
MATRIX = (
    ('0922','7455 7400 750','4966 v5 4966+v5','GMAC'),
    ('100','7400 750','5144','GMAC'),
    ('101','7400 750','5157','GMAC'),
    ('102','7400 750 7447a 7455','4966','GMAC'),
    ('103','7400 750 7455','9700','RTL8139'),
    ('104','7447a 7400 750','9700','RTL8139'),
    ('105','7447a dual 7400','9700','RTL8139'),
)


def machines():
    for system,cpus,cards,net in MATRIX:
        for card in cards.split():
            for cpu in cpus.split():
                yield f'{system}-{cpu}-{card}',system,cpu,card,net


def profiles(system,card):
    if system=='0922':
        yield from ('negative','gl','rave','pharos-gl','pharos-rave-e0')
        if 'v5' in card:
            if card!='v5':
                yield 'pharos-rave-e2'
            yield from ('glide-16-probe','glide-32-probe','pharos-fx16','pharos-fx32','glide-16')
            # Keep W last. Its FIFO fault must not hide later workloads.
            for name in 'triangles strip rgb565 argb1555 blend z fog chroma lfb swap w'.split():
                yield 'glide-32-'+name
    else:
        yield from ('gl','pharos-gl')
        if system in ('104','105'):
            yield 'pharos-r300'
        if system=='104':
            yield from ('classic-gl','classic-witness-rave-d0-e0-win','classic-witness-rave-d0-e0-full',
                        'classic-witness-pharos-rave-e0','classic-witness-pharos-gl')


def configuration(log,cpu,card):
    if f'pvr={PVR[cpu]}' not in log:
        return False
    if ('--voodoo5' in log)!=('v5' in card) or ('--voodoo5-second' in log)!=('+' in card):
        return False
    args = re.findall(r'(?:--radeon-id |PT_RADEON_ID=)([0-9a-fA-F]+)',log)
    if card not in ('9700','v5') and (not args or set(args)!={card[:4]}):
        return False
    if card=='9700' and args and set(args)!={'4e44'}:
        return False
    return ('PT_CPUS=2' in log)==(cpu=='dual')


def inspect(path,system,cpu,card,profile):
    folder = path/'report'
    if not (folder/'result.txt').exists():
        return 'MISSING','no journal',None
    text = (folder/'result.txt').read_bytes().decode('mac_roman').splitlines()
    if not text or not text[-1].startswith('# end '):
        last = [line for line in text if line.startswith(('# begin ','# phase='))]
        return 'INTERRUPTED',' / '.join(last[-2:]),None
    identity,rows = read(folder)
    head = fields(text[0].split())
    classic = profile.startswith('classic-')
    native = system!='0922' and not classic
    selector = profile.removeprefix('classic-').removeprefix('witness-')
    if (not text[0].startswith('# antiochus9 v3 ') or head.get('filter')!=selector or
        (native and (head.get('native')!='osx' or not head.get('os','').startswith(system)
                     or head.get('cpus')!=('2' if cpu=='dual' else '1'))) or
        (not native and (head.get('classic')!=str(int(classic)) or head.get('os')!='0922'))):
        return 'INVALID','profile, OS or CPU count',None
    if 'mock' in head or not (native or (head.get('bbox_err')=='0' if classic else head.get('bbox_err') in ('0','-5551'))):
        return 'INVALID','mock or unknown environment',None
    if any(k!=selector and not k.startswith(selector+'-') for k in rows):
        return 'INVALID','foreign case',None
    console = path/'console.txt'
    if not console.exists():
        return 'UNVERIFIED','console missing',None
    log = console.read_bytes().decode('mac_roman').splitlines()
    cfg = next((l for l in log if l.startswith('ptolemy config:')), '')
    if len([l for l in log if l.startswith('ptolemy config:')])!=1 or 'OPTICS_INTERNAL=1' not in cfg.split():
        return 'UNVERIFIED','require one run at explicit 1x',None
    if not configuration(cfg,cpu,card) or ('--network-gmac' in cfg)!=(system in ('0922','100','101','102')):
        return 'INVALID','PVR, topology, network or graphics selection',None
    if any('voodoo5 fifo' in l and ' fault: at ' in l for l in log):
        return 'FAIL','VSA FIFO fault',None
    if profile=='negative':
        if (list(rows)!=['negative'] or rows['negative'][0]!='FAIL' or
            not {'bad=1','max=255','timeout=0'}<=set(rows['negative'][1]) or
            '# first x=127 y=127 actual=0,0,255 kat=0,0,0' not in text):
            return 'FAIL','negative control',None
        return 'PASS','injected error detected',(identity,rows)
    proofs = ''
    if 'witness-' in profile:
        proofs = ' display='+('FAIL' if verify(folder) else 'pass')
    failed = [k for k,v in rows.items() if v[0]=='FAIL']
    if failed or 'display=FAIL' in proofs:
        return 'FAIL',','.join(failed)+proofs,None
    passing = [k for k,v in rows.items() if v[0]=='pass']
    if not passing:
        return 'UNCOVERED','no passing case',None
    if selector in ('gl','pharos-gl','pharos-r300'):
        if not any(l.startswith('# selection ') and 'accel=1' in l.split() for l in text):
            return 'UNVERIFIED','accelerated format not selected',None
        if native:
            engines = [l.lower() for l in text if l.startswith('# native renderer=')]
        else:
            engines = [l.lower() for l in text if l.startswith('# active ') and 'accel=1' in l.split()]
        if not engines or any('software' in l or 'generic' in l for l in engines):
            return 'UNVERIFIED','GL renderer',None
        if card!='v5' and not any('radeon' in l for l in engines):
            return 'UNVERIFIED','Radeon GL renderer',None
        if 'v5' in card and (selector=='gl' or card=='v5') and not any(
                '3dfx' in l or 'voodoo' in l for l in engines):
            return 'UNVERIFIED','3dfx GL renderer',None
    if selector.startswith(('glide-','pharos-fx')):
        if not any(l.startswith('# glide boards=') and 'sst=0' in l for l in text):
            return 'UNVERIFIED','Glide board',None
    if selector.startswith('pharos-rave-e'):
        vendor = '11' if card=='v5' or selector.endswith('e2') else '1'
        if not any(re.fullmatch(r'# rave d[0-9]+ '+selector.split('-')[-1]+' vendor='+vendor+' .*',l) for l in text):
            return 'UNVERIFIED','RAVE engine order',None
    if selector=='gl':
        hw = [k for k in rows if '-hw' in k]
        cases = set('fill texture upload depth-blend stencil geometry scene packed env combine multi fog light dxt1 multi-named'.split())
        groups = {'-'.join(k.split('-')[:3]) for k in hw}
        if not groups or not any('-hw' in k for k in passing):
            return 'UNCOVERED','accelerated GL',None
        for group in groups:
            prefix = group+('-native-' if native else '-')
            if {k[len(prefix):] for k in hw if k.startswith(prefix)}!=cases:
                return 'UNCOVERED','incomplete GL set '+prefix,None
        if native:
            capture = [fields(l.split()) for l in text if l.startswith('# scanout ')]
            if len(capture)!=1 or 'rgb' not in capture[0]:
                return 'UNVERIFIED','native scanout unavailable',None
            d = image(folder,1,'d',capture[0]['rgb'])
            row = fields(rows[hw[0]][1])
            k = image(folder,1,'k',row['kat'])
            diff = metrics(d,k,int(row['tol']))
            if diff!=(int(capture[0]['bad']),int(capture[0]['max'])):
                raise ValueError('scanout summary')
            if diff[0]:
                return 'REVIEW',f'display bad={diff[0]} peak={diff[1]}',None
        elif not any('oracle=KAT+AGL' in rows[k][1] for k in hw):
            return 'UNVERIFIED','no accelerated GL pair',None
    if selector.startswith('pharos-'):
        if set(passing)!={selector+'-'+str(j) for j in range(1,4)} or any('oracle=PHAROS' not in rows[k][1] for k in passing):
            return 'UNCOVERED','incomplete flight',None
        if selector=='pharos-r300':
            fbo = [l for l in text if l.startswith('# fbo ')]
            stages = [l.partition(' log=')[0] for l in text if l.startswith('# shader ')]
            setup = [f'# fbo pass={j} width={width} status=8cd5' for j,width in enumerate((2048,1024,1024))]
            ok = ['# shader stage=-1 query=8b81 ok=1']
            ok += [f'# shader stage={j} query={key} ok=1' for j in range(3) for key in ('8b81','8b82')]
            if fbo!=setup*3 or stages!=ok*3:
                return 'UNVERIFIED','incomplete R300 path',None
    if selector.startswith('glide-') and len(passing)!=(12 if selector=='glide-16' else 1):
        return 'UNCOVERED','Glide coverage',None
    if selector.startswith('rave'):
        if len(rows)<(7 if classic else 14):
            return 'UNCOVERED','RAVE coverage',None
        vendors = {'11'} if card=='v5' else {'1','11'} if '+' in card else {'1'}
        for vendor in vendors:
            devices = [l.split()[2:4] for l in text if l.startswith('# rave ') and ('vendor='+vendor) in l.split()]
            if not devices or not any(k.startswith(f'rave-{d}-{e}-') for d,e in devices for k in passing):
                return 'UNVERIFIED','RAVE vendor '+vendor,None
        if '+' in card and not any(k.startswith('rave-d1-') for k in passing):
            return 'UNCOVERED','second screen',None
    skip = [k for k,v in rows.items() if v[0]=='skip']
    return ('REVIEW' if skip else 'PASS'),('skips='+','.join(skip) if skip else 'complete')+proofs,(identity,rows)


def intervals(output,path,name,profile,attempt,state):
    current = None
    for line in (path/'report/result.txt').read_bytes().decode('mac_roman').splitlines():
        if line.startswith('# begin '):
            current = line.split()[-1]
        if line.startswith('# pace '):
            _,_,base,*spans = line.split()
            for i,pair in enumerate(spans):
                elapsed,prep = map(int,pair.split('/'))
                print(name,profile,attempt,state,current,int(base)+i,elapsed,prep,elapsed-prep,sep='\t',file=output)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('root',nargs='?',type=Path)
    p.add_argument('--machine',choices=[m[0] for m in machines()])
    p.add_argument('--repeat',type=int,choices=(1,3),default=3)
    p.add_argument('--frames',type=Path,help='new TSV file for validated frame intervals')
    a = p.parse_args()
    if a.frames and not a.root:
        p.error('--frames needs a results root')
    output = a.frames.open('x') if a.frames else None
    if output:
        print('machine\tprofile\trepeat\tstatus\tcase\tframe\ttotal_us\tprep_us\trest_us',file=output)
    counts = Counter()
    print('machine\tnet\tprofile\trepeat\tstatus\tdetail')
    for name,os,cpu,card,net in machines():
        if a.machine and a.machine!=name:
            continue
        for profile in profiles(os,card):
            if not a.root:
                print(name,net,profile,a.repeat,'PLAN','-',sep='\t')
                continue
            first = None
            for i in range(1,a.repeat+1):
                path = a.root/name/profile/str(i)
                try:
                    with redirect_stdout(io.StringIO()):
                        state,detail,digest = inspect(path,os,cpu,card,profile)
                    if first is not None and digest is not None and first!=digest:
                        state,detail='UNSTABLE','identity, pixel hashes or results changed'
                    if digest is not None and first is None:
                        first=digest
                except (ValueError,KeyError,IndexError,OSError,struct.error,zlib.error) as e:
                    state,detail='INVALID',str(e)
                if output and 'pharos-' in profile and state in ('PASS','REVIEW','UNSTABLE','FAIL'):
                    intervals(output,path,name,profile,i,state)
                counts[state]+=1
                print(name,net,profile,i,state,detail,sep='\t')
    if output:
        output.close()
    if a.root:
        print(dict(counts),file=sys.stderr)
        return int(set(counts)!={'PASS'})
    return 0


if __name__=='__main__':
    raise SystemExit(main())
