#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline report and packaging fixtures. No guest or graphics driver involved."""
from pathlib import Path
import sys
import tempfile
from compare import read
from watch import progress
from inspection import corrupt, pixel_error, timing
from macbin import forks


def rejects(fn, arg):
    try:
        fn(arg)
    except (ValueError, OSError):
        return
    raise AssertionError('bad fixture accepted')


raw = Path(sys.argv[1]).read_bytes()
pef, resource = forks(raw)
assert b'InterfaceLib' in pef and len(resource) > 256
rejects(forks, raw[:91] + bytes(8) + raw[99:])
rejects(forks, raw[:128+len(pef)])
token = '0011223344556677'
assert progress(b'A9 0011223344556677 9 done', token) == (9, 'done')
assert progress(b'A9 0000000000000000 9 done', token) is None
assert progress(b'# begin 3 gl-d1-hw123-fill\n# note\n', None) == (3, 'gl-d1-hw123-fill')
head = ('# antiochus9 v1 os=0922 bbox_err=-5551 bbox=00000000 classic=0 filter=negative\n'
        '# control injected 2/16384 detected\n# begin 1 negative\n')
fail = ('negative FAIL n=1 ticks=1 timeout=0 oracle=KAT tol=0 bad=1 max=255 sw=0 swbad=0 swmax=0 '
        'cross=0 crossmax=0 rgb=18044fa8 kat=a7039dc5 ref=00000000\n')
end = '# end n=1 pass=0 FAIL=1 skip=0\n'
assert progress((head+fail+end).encode(), None) == (1, 'done')
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    report = path / 'result.txt'
    base = b'P6\n128 128\n255\n' + bytes(128*128*3)
    (path / '0001-k.ppm').write_bytes(base)
    actual = path / '0001-a.ppm'
    actual.write_bytes(base[:-1] + b'\xff')
    report.write_text(head+fail+end)
    assert read(path)[1]['negative'][0] == 'FAIL'
    for bad in [head, head+fail, head+fail+fail+end, head+fail.replace('bad=1','bad=2')+end,
                head+fail.replace('FAIL','pass')+end.replace('pass=0 FAIL=1','pass=1 FAIL=0')]:
        report.write_text(bad)
        rejects(read, path)
    report.write_text(head+fail+end)
    actual.write_bytes(base)
    rejects(read, path)
    ok = fail.replace('FAIL','pass').replace('bad=1 max=255','bad=0 max=0').replace('18044fa8','a7039dc5')
    report.write_text(head+ok+end.replace('pass=0 FAIL=1','pass=1 FAIL=0'))
    assert read(path)[1]['negative'][0] == 'pass'
    start = head.replace('v1 ', 'v2 ')
    closed = '# committed 1 negative   \n'
    pending = 'negative FAIL n=1 timeout=unknown interrupted\n'
    report.write_text(start+closed+ok+end.replace('pass=0 FAIL=1','pass=1 FAIL=0'))
    assert read(path)[1]['negative'][0] == 'pass'
    pair = (start+closed+'# target_status=0 reference_status=0\n'+ok+end.replace('pass=0 FAIL=1','pass=1 FAIL=0'))
    pair = pair.replace('negative','gl-d0-hw21000-fill').replace('oracle=KAT ','oracle=KAT+AGL ')
    pair = pair.replace('sw=0','sw=1').replace('ref=00000000','ref=a7039dc5')
    report.write_text(pair)
    assert read(path)[1]['gl-d0-hw21000-fill'][0] == 'pass'
    for bad in (pair.replace('reference_status=0','reference_status=3'), pair.replace('ref=a7039dc5','ref=00000000'),
                start+pending, start+pending+end, start+closed+closed+fail+end, start+fail+end,
                start+closed.replace('1 ', '2 ')+fail+end, start+closed+fail.replace('timeout=0','timeout=1')+end):
        report.write_text(bad)
        rejects(read, path)
    actual.write_bytes(base[:-1] + b'\xff')
    report.write_text(start+closed+fail+end)
    assert read(path)[1]['negative'][0] == 'FAIL'
    late = fail.replace('ticks=1 timeout=0', 'ticks=1201 timeout=1')
    report.write_text(start+closed+late+end)
    assert read(path)[1]['negative'][0] == 'FAIL'
    report.write_text(pair.replace('v2 ', 'v3 '))
    assert read(path)[1]['gl-d0-hw21000-fill'][0] == 'pass'
spans = [(16000,1700)]*72
assert timing(spans)['stalls']==0
spans[17] = (93000,1700)
assert timing(spans)['stalls']==1 and timing(spans)['worst']==17
rejects(timing,spans[1:])
ref = bytes([128])*(640*400*3)
frame = bytearray(ref)
assert not corrupt(pixel_error(frame,ref))
frame[(390*640+254)*3]=0
assert corrupt(pixel_error(frame,ref))
frame[:] = ref
for y in range(64,80):
    frame[(y*640+16)*3:(y*640+32)*3] = bytes(48)
assert corrupt(pixel_error(frame,ref))
assert corrupt(pixel_error(bytes(len(ref)),ref))
print('OK: Pharos timing, block loss, blank image, marker, v3 pair')
print('OK: MacBinary, progress, single-pixel mismatch, truncation, duplicate, forged pass, altered image, v2 checkpoint, timeout')

from release import machines, profiles, configuration, inspect

matrix = list(machines())
assert len(matrix)==len({r[0] for r in matrix})==26
assert sum(len(list(profiles(system,card))) for _,system,_,card,_ in matrix)==199
dual = 'ptolemy config: pvr=80030102 args: --radeon-fast env: PT_CPUS=2 OPTICS_INTERNAL=1'
assert configuration(dual,'dual','9700')
assert not configuration(dual,'7447a','9700')
assert not configuration(dual,'dual','4966')
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    def check():
        return inspect(root,'0922','7455','4966','negative')[0]
    assert check()=='MISSING'
    folder = root/'report'
    folder.mkdir()
    journal = folder/'result.txt'
    header = start.replace('v2 ','v3 ')+closed+'# first x=127 y=127 actual=0,0,255 kat=0,0,0\n'
    journal.write_text(header)
    assert check()=='INTERRUPTED'
    journal.write_text(header+fail+end)
    (folder/'0001-k.ppm').write_bytes(base)
    (folder/'0001-a.ppm').write_bytes(base[:-1]+b'\xff')
    assert check()=='UNVERIFIED'
    console = root/'console.txt'
    cfg = 'ptolemy config: pvr=80010303 args: --network-gmac --radeon-id 4966 env: OPTICS_INTERNAL=1\n'
    console.write_text(cfg)
    assert check()=='PASS'
    console.write_text(cfg.replace('4966','5144'))
    assert check()=='INVALID'
    console.write_text(cfg+'voodoo5 fifo 0 fault: at 18408\n')
    assert check()=='FAIL'
print('OK: release matrix, negative control, wrong configuration, interruption, missing evidence, FIFO fault')
