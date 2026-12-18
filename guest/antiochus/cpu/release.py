#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Audit one machine. Never infer which engine ran from matching states."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys
import struct
from compare import audit,packet


# The binary hash alone does not bind the expectations, masks or names.
FLOOR={
    False: ('79fad06292f5373142457c48a855488057851b873e6dc7b0e26eef782cbd323c',9922,2910),
    True:  ('06f584a5c40feb543d498d47712537b5a7e2ad20d58b5c326785b6b17bffea82',15314,3230),
}


def floor(folder,m):
    digest,passed,unknown=FLOOR[m['vmx']]
    if hashlib.sha256((folder/'cases.json').read_bytes()).hexdigest()!=digest:
        raise ValueError('unapproved corpus, labels or expectations')
    return {'PASS':passed,'UNVERIFIED':unknown}


def witness(folder,ref,expected):
    report=json.loads((folder/'watch.json').read_text())
    if any(report[k]!=0 for k in ('exit','sync','detach')): raise EOFError(str(folder))
    elapsed=report['seconds']
    if not 0<elapsed<=540: raise ValueError('invalid duration')
    log=(folder/'console.txt').read_text(errors='replace')
    marker='interpreter pages 18002000-18004000 user only'
    steps=sum(int(x) for x in re.findall(r'interpreter range steps=(\d+)',log))
    seen=sum(int(x) for x in re.findall(r'\[block 18002000: (\d+) passes\]',log))
    if ref:
        if marker not in log or 'interpreter first user pc=18002000' not in log or steps<expected or seen:
            raise ValueError('interpreter evidence incomplete '+str(folder))
    elif 'interpreter pages ' in log or steps or not seen:
        raise ValueError('JIT evidence incomplete '+str(folder))
    return elapsed


def main():
    p=argparse.ArgumentParser()
    p.add_argument('packet',type=Path)
    p.add_argument('machine',type=Path)
    p.add_argument('new',type=Path)
    p.add_argument('--pilot',action='store_true',help='one pair, no repeat qualification')
    a=p.parse_args()
    m,raw=packet(a.packet)
    expected=floor(a.packet,m)
    passes=struct.unpack_from('>I',raw,24)[0]+3
    # A successful first attempt skips the seven failure-path instructions.
    def minimum(c):
        name=c['id'].split(':')[0]
        n=len(c['words'])
        if name=='stwcx.' and n==11: return 4
        return n-(name in ('b','bc','bclr','bcctr','cmp-branch'))
    lower=sum((minimum(c)+1)*passes+3 for c in m['cases'])
    a.new.mkdir()
    rows={}
    for n in range(1,2 if a.pilot else 3):
        paths=[a.machine/profile/str(n) for profile in ('jit','ref')]
        elapsed=sum(witness(d,i,lower) for i,d in enumerate(paths))
        if elapsed>600: raise ValueError('pair exceeds 600 s')
        pairs=[('pair',paths[0],paths[1])]
        if n==2:
            pairs.extend((d.parent.name+'-repeat',d.parent/'1',d) for d in paths)
        for tag,l,r in pairs:
            key=f'{tag}-{n}'
            folder=a.new/key
            status=audit(a.packet,l/'state.bin',r/'state.bin',folder,repeat=tag!='pair')
            counts=json.loads((folder/'summary.json').read_text())['counts']
            rows[key]=dict(blocked=bool(status or counts!=expected),counts=counts,pair_seconds=elapsed)
    verdict='BLOCK' if any(r['blocked'] for r in rows.values()) else ('PILOT' if a.pilot else 'PASS')
    (a.new/'review.json').write_text(json.dumps(dict(verdict=verdict,floor=expected,sha256=m['sha256'],pairs=rows),indent=2)+'\n')
    print(verdict)
    return int(verdict=='BLOCK')


if __name__=='__main__':
    try: sys.exit(main())
    except FileNotFoundError as e: print('MISSING',e);sys.exit(2)
    except EOFError as e: print('INTERRUPTED',e);sys.exit(2)
    except (ValueError,KeyError,IndexError,TypeError,struct.error,OSError) as e: print('INVALID',e);sys.exit(2)
