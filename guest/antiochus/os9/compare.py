#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate one run folder, or compare repeated runs of the same profile."""
import argparse
from pathlib import Path
import re
from collections import Counter
from inspection import validate


def fields(items):
    return dict(item.split('=', 1) for item in items if '=' in item)


def image(folder, n, tag, digest):
    path = folder / ('%04d-%s.ppm' % (n, tag))
    data = path.read_bytes()
    width,height = (640,400) if '-' in tag else (128,128)
    header = f'P6\n{width} {height}\n255\n'.encode()
    if not data.startswith(header) or len(data) != len(header) + width * height * 3:
        raise ValueError(f'{path}: damaged image')
    h = 2166136261
    for x in data[len(header):]:
        h = ((h ^ x) * 16777619) & 0xffffffff
    if digest != '%08x' % h:
        raise ValueError(f'{path}: hash mismatch')
    return data[len(header):]


def metrics(a, b, tol):
    diff = [abs(x-y) for x, y in zip(a, b)]
    return sum(max(diff[i:i+3]) > tol for i in range(0, len(diff), 3)), max(diff)


def incomplete(lines):
    for line in reversed(lines):
        hit = re.fullmatch(r'# begin ([0-9]+) ([a-z0-9-]+)', line)
        if hit:
            n, key = hit.groups()
            return f'incomplete run, last begin {n} {key}'
    return 'incomplete run or failed control'


def read(folder):
    text = (folder / 'result.txt').read_bytes().decode('mac_roman')
    lines = text.splitlines()
    if (not text.endswith('\n') or not lines or not lines[0].startswith(('# antiochus9 v1 ', '# antiochus9 v2 ', '# antiochus9 v3 '))
            or not lines[-1].startswith('# end ') or '# control injected 2/16384 detected' not in lines):
        raise ValueError(f'{folder}: {incomplete(lines)}')
    v2 = not lines[0].startswith('# antiochus9 v1 ')
    rows, identity, pending, committed = {}, [], None, False
    samples,checks = [],[]
    native = ' native=osx ' in lines[0]
    selector = fields(lines[0].split()).get('filter','')
    scan = re.fullmatch(r'scan([01]\d|2[0-3])-(pharos-.*)',selector)
    if selector.startswith('scan') and not scan:
        raise ValueError('invalid scan profile')
    keys = tuple(int(scan[1])+step for step in (0,24,48)) if scan else (0,35,71)
    for line in lines[:-1]:
        if line.startswith(('# antiochus9 ', '# display ', '# renderer ', '# active ', '# rave ', '# glide ',
                            '# ext ', '# format ', '# selection ', '# target_status=', '# packed ', '# texture ',
                            '# fog ', '# samples ', '# check ', '# multi ', '# native ', '# scanout ', '# fbo ', '# ultra ')):
            identity.append(line)
        if line.startswith('# begin '):
            if pending:
                raise ValueError('interrupted case ' + pending)
            _, _, n, pending = line.split()
            committed, gl_status = False, None
            samples,checks = [],[]
            if int(n) != len(rows) + 1 or pending in rows:
                raise ValueError('duplicate or out-of-order case')
        elif line.startswith('# pace '):
            _,_,first,*spans = line.split()
            if not pending or int(first)!=len(samples) or len(spans)!=12:
                raise ValueError('invalid frame order')
            samples.extend(tuple(map(int,part.split('/'))) for part in spans)
        elif line.startswith('# check '):
            checks.append(fields(line.split()))
        elif line.startswith('# target_status='):
            gl_status = fields(line.split())
        elif line.startswith('# committed '):
            if not v2 or not pending or committed or line.rstrip() != f'# committed {len(rows)+1} {pending}':
                raise ValueError('invalid commit marker')
            committed = True
        elif not line.startswith('# '):
            if v2 and not committed:
                raise ValueError('uncommitted case')
            key, status, *details = line.split()
            values = fields(details)
            if key != pending or status not in ('pass', 'FAIL', 'skip') or int(values['n']) != len(rows)+1:
                raise ValueError('invalid case or missing start')
            n = int(values['n'])
            if v2 and (int(values['ticks']) < 0 or int(values['timeout']) != int(int(values['ticks']) > 1200)
                       or (int(values['timeout']) and status != 'FAIL')):
                raise ValueError('invalid case timing')
            if status == 'pass' and ('oracle' not in values or int(values['timeout']) or int(values['ticks']) > 1200):
                raise ValueError('unverified pass')
            if key.startswith('pharos-') and 'oracle' in values:
                if values['oracle']!='PHAROS' or not lines[0].startswith('# antiochus9 v3 '):
                    raise ValueError('invalid scene oracle')
                validate(folder,n,status,values,samples,checks,image,keys)
                details = [d for d in details if not d.startswith(('fps100=','p50us=','p95us=','maxus=','worst=','stalls='))]
            elif 'oracle' in values:
                tol = int(values['tol'])
                sw = int(values['sw'])
                if values['oracle'] not in ('KAT','KAT+AGL','KAT-screen','KAT-LFB') or (values['oracle'] == 'KAT+AGL') != bool(sw):
                    raise ValueError('invalid reference path')
                if v2 and key.startswith('gl-') and (not gl_status or gl_status['target_status'] != '0'
                        or gl_status['reference_status'] not in ('0','1','2','4')
                        or (gl_status['reference_status']=='0') != bool(sw)):
                    raise ValueError('invalid GL reference status')
                if not all(re.fullmatch('[0-9a-f]{8}', values[field]) for field in ('rgb', 'kat', 'ref')):
                    raise ValueError('invalid RGB digest')
                if not 0 <= tol <= 9 or sw not in (0, 1):
                    raise ValueError('invalid threshold or reference')
                if status == 'pass' and any(int(values[a]) or not 0 <= int(values[b]) <= tol
                        for a, b in [('bad','max'), ('swbad','swmax'), ('cross','crossmax')]):
                    raise ValueError('mismatching pixels in pass')
                if status == 'pass' and not int(values['max']) and values['rgb'] != values['kat']:
                    raise ValueError('zero difference but unequal hashes')
                if status == 'pass' and sw and (
                        (not int(values['swmax']) and values['ref'] != values['kat']) or
                        (not int(values['crossmax']) and values['ref'] != values['rgb'])):
                    raise ValueError('zero reference difference but unequal hashes')
                if native and status=='pass':
                    a = image(folder,n,'a',values['rgb'])
                    k = image(folder,n,'k',values['kat'])
                    if metrics(a,k,tol)!=(0,int(values['max'])):
                        raise ValueError('incorrect native pass')
                if status == 'FAIL' and (v2 or not int(values['timeout'])):
                    a = image(folder, n, 'a', values['rgb'])
                    k = image(folder, n, 'k', values['kat'])
                    checks = [(a, k, 'bad', 'max')]
                    if sw:
                        s = image(folder, n, 's', values['ref'])
                        checks.extend([(s,k,'swbad','swmax'), (a,s,'cross','crossmax')])
                    for left, right, bad, peak in checks:
                        if metrics(left,right,tol) != (int(values[bad]),int(values[peak])):
                            raise ValueError(f'{key}: inconsistent {bad}/{peak}')
                    if not int(values["timeout"]) and not any(int(values[c[2]]) for c in checks):
                        raise ValueError('FAIL without a measured mismatch')
            rows[key] = (status, tuple(v for v in details if not v.startswith(('ticks=', 'n='))))
            pending = None
    counts = Counter(v[0] for v in rows.values())
    expected = '# end n=%d pass=%d FAIL=%d skip=%d' % (len(rows),counts['pass'],counts['FAIL'],counts['skip'])
    if pending or not rows or lines[-1] != expected:
        raise ValueError(f'{folder}: invalid totals or missing result')
    return identity, rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--scan', action='store_true', help='verify a complete set of 24 diagnostic replays')
    parser.add_argument('folder', nargs='+', type=Path)
    parser.add_argument('--require', action='append', default=[], help='case prefix required to have at least one pass')
    parser.add_argument('--require-pair', action='store_true', help='require a passing hardware + software AGL comparison')
    args = parser.parse_args()
    previous = None
    triplets = set()
    rc = 0
    for path in args.folder:
        identity, rows = read(path)
        print(path, dict(Counter(row[0] for row in rows.values())))
        for key, row in rows.items():
            if row[0] != 'pass':
                print(key, row[0], *row[1])
        if args.scan:
            profile = fields(identity[0].split())['filter']
            hit = re.fullmatch(r'scan([01]\d|2[0-3])-(pharos-.*)',profile)
            if not hit or hit[1] in triplets:
                raise ValueError('missing or duplicate scan number')
            triplets.add(hit[1])
            if set(rows)!={hit[2]+'-'+str(i) for i in range(1,4)} or any(
                    state!='pass' or 'oracle=PHAROS' not in details for state,details in rows.values()):
                raise ValueError('incomplete or failed scan')
            identity = [l.replace('filter='+profile,'filter='+hit[2]) for l in identity if not l.startswith('# check ')]
        if previous is not None and previous != (identity, rows):
            print('identity or case changes:', [k for k in rows.keys() | previous[1].keys()
                                                if rows.get(k) != previous[1].get(k)])
            rc = 2
        previous = identity, rows
        for prefix in args.require or ([] if any(v[0]=='FAIL' for v in rows.values()) else ['']):
            if not any(k.startswith(prefix) and v[0]=='pass' for k, v in rows.items()):
                print('missing passing coverage:', prefix or 'any case')
                rc = 2
        if args.require_pair and not any(k.startswith('gl-') and '-hw' in k and row[0] == 'pass'
                                         and 'oracle=KAT+AGL' in row[1] for k, row in rows.items()):
            print('no passing AGL pair')
            rc = 2
        if any(row[0] == 'FAIL' for row in rows.values()):
            rc = max(rc, 1)
    if args.scan and len(triplets)!=24:
        raise ValueError('need scans 00 to 23')
    return rc


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (OSError, ValueError, KeyError) as e:
        print(e)
        raise SystemExit(2)
