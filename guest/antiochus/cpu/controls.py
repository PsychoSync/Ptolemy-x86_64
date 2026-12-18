#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise actual PowerPC code on the host fixture, including the negative controls."""
from pathlib import Path
import json
import os
import struct
import subprocess
import sys
from compare import audit,packet,repro,states
from capsule import STATE,pack

folder,stand,work=map(Path,sys.argv[1:])
m,_=packet(folder)
case=next(c for c in m['cases'] if c['id']=='fr-control:0')
one=work/'one'
repro(one,folder,m,case)
_,blob=packet(one)
exe=one/'antiochus-cpu'


def run(name,image=exe,**env):
    out=work/name
    with out.open('xb') as f,(work/(name+'.log')).open('xb') as log:
        subprocess.run([stand.resolve(),image],stdout=f,stderr=log,timeout=15,check=True,env=dict(os.environ,**env))
    return out


def expect(tag,status,left,right,meta=one):
    out=work/tag
    audit(meta,left,right,out)
    found=json.loads((out/'summary.json').read_text())['counts']
    if found!={status:1}: raise SystemExit((tag,found))
    if status!='PASS': packet(out/'repro/0')
    print(tag,status)


jit=run('jit')
ref=run('ref',PT_INTERP_RANGE='18002000-18004000')
if 'interpreter range steps=137' not in (work/'ref.log').read_text(): raise SystemExit('range not active')
expect('baseline','PASS',jit,ref)
expect('fr-off','DIFF-JIT',run('fr0',PT_FP_FR='0'),ref)
bad=work/'bad'
repro(bad,folder,m,case)
k=bad/'cases.json'
meta=json.loads(k.read_text())
meta['cases'][0]['check']['229'][0]^=1<<18
k.write_text(json.dumps(meta))
expect('bad-oracle','FAIL',jit,ref,bad)
# Simulate a bad instruction fetch after deployment. Never install this image.
image=bytearray(exe.read_bytes())
h=struct.unpack('>8I',blob[:32])
off=8192+64+4*(h[4]+h[5]+STATE+3)
if image[off:off+4]!=pack(case['words']): raise SystemExit('wrong slot')
image[off:off+4]=pack([0x60000000])
fault=work/'wrong-fetch'
fault.write_bytes(image)
expect('bad-op','DIFF-JIT',run('wrong',fault),ref)
for label,data,exc in [('partial',jit.read_bytes()[:-4],EOFError),
                       ('identity',b'X'+jit.read_bytes()[1:],ValueError),
                       ('junk',jit.read_bytes()[:-4]+bytes(4)+b'AEND',ValueError)]:
    path=work/label
    path.write_bytes(data)
    try: list(states(path,blob))
    except exc: print(label,'rejected')
    else: raise SystemExit('accepted '+label)

# Prefix a simulated lost reservation, including the guest's real check before retry.
from capsule import x
sc=next(c for c in m['cases'] if c['id']=='stwcx.:26')
w=sc['words']
load=x(23,6,27,28)
def mtcr(r):
    return 31<<26|r<<21|255<<12|144<<1

for tag,words,status in [
        ('lost-ok',[load,mtcr(11)]+w[3:9]+w,'PASS'),
        ('lost-write',[load,x(151,5,27,28),mtcr(11)]+w[3:9]+w,'FAIL'),
        ('lost-cr',[load,mtcr(5)]+w[3:9]+w,'FAIL'),
        ('lost-limit',[load,mtcr(11)]+w[2:],'FAIL'),
        ('false-success',[load,mtcr(11),19<<26|2<<21|2<<16|2<<11|289<<1]+w[-1:],'FAIL')]:
    path=work/(tag+'-in')
    repro(path,folder,m,dict(sc,words=words))
    binary=path/'antiochus-cpu'
    expect(tag,status,run(tag+'-jit',binary),run(tag+'-ref',binary,PT_INTERP_RANGE='18002000-18004000'),path)

if m['vmx']:
    from capsule import spr,NOP
    vr=next(c for c in m['cases'] if c['id']=='mtspr:15')
    w=vr['words']
    def clear(reg):
        return 4<<26|reg<<21|reg<<16|reg<<11|0x4c4
    for tag,words,status in [
            ('vr-unused',w[:1]+[clear(2)]+w[1:],'PASS'),
            ('vr-live',w[:1]+[clear(31)]+w[1:],'FAIL'),
            ('vr-write',[NOP]+w[1:],'FAIL'),
            ('vr-read',w[:1]+[spr(7,8)]+w[2:],'FAIL'),
            ('vr-restore',w[:2]+[NOP]+w[3:],'FAIL'),
            ('vr-undefined',w[:3]+w[4:],'FAIL')]:
        path=work/(tag+'-in')
        repro(path,folder,m,dict(vr,words=words))
        binary=path/'antiochus-cpu'
        expect(tag,status,run(tag+'-jit',binary),run(tag+'-ref',binary,PT_INTERP_RANGE='18002000-18004000'),path)
