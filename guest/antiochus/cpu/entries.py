#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Rank first interpreter entries in the slot, excluding publication and the runner."""
import collections,re,sys
from pathlib import Path
from compare import packet
m,_=packet(Path(sys.argv[1]))
idx=collections.defaultdict(set)
for c in m['cases']:
    if len(c['words'])==1 or c['group']!='sequence':
        idx[c['words'][0]].add(c['id'].split(':')[0])
ref=Path(sys.argv[3]).read_text(errors='replace')
total=sum(map(int,re.findall(r'interpreter range steps=(\d+)',ref)))
log=Path(sys.argv[2]).read_text(errors='replace')
if re.findall(r'^ac1-lost (\d+)',log,re.M)!=['0'] or not total:sys.exit('incomplete measurement')
reasons='no_form unavailable enable rn nan inf denormal zero non_single range XX OX UX ZX VX exception LE'.split()
events=collections.Counter()
why=collections.defaultdict(collections.Counter)
for pc,w,flags,n in re.findall(r'^ac1-entry (\w+) (\w+) (\w+) (\d+)',log,re.M):
    k='/'.join(sorted(idx[int(w,16)])) or '0x'+w
    events[k]+=int(n)
    why[k]['+'.join(label for i,label in enumerate(reasons) if int(flags,16)>>i&1) or 'unresolved']+=int(n)
print('opcode\tentries\tper_M_all_slot_steps\tref_steps\tsigns_count')
for k,n in events.most_common():
    print(k,n,round(1e6*n/total,2),total,','.join(f'{reason}={v}' for reason,v in why[k].most_common()),sep='\t')
