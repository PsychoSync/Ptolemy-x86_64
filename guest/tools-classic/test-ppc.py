#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Usage: python3 guest/tools-classic/test-ppc.py OUT/tools.pef   (build.sh's second output; needs pip install unicorn)
# Runs the built extension itself, the PowerPC code of tools.S and agent.c, in unicorn: loaded as mkpef.py's loader
# does it, with InterfaceLib's routines and the engine's call as stand-ins. Where test-agent.c checks what the
# agent decides, this checks that the built code does it: the entry, the calls through transition vectors with their
# arguments in order, the data reached from r2, the hash, the 68k filter's bytes.
import hashlib, os, struct, sys
from unicorn import *
from unicorn.ppc_const import *
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkpef
C, D, I, HEAP, STACK, STOP = 0x10000000, 0x20000000, 0x30000000, 0x40000000, 0x50000000, 0x60000000
code, data, names, main = mkpef.load(open(sys.argv[1], 'rb').read(), C, D, I)
mu = Uc(UC_ARCH_PPC, UC_MODE_PPC32 | UC_MODE_BIG_ENDIAN)
for base, size in ((0, 0x10000), (C, 0x10000), (D, 0x10000), (I, 0x10000), (HEAP, 0x100000), (STACK, 0x100000), (STOP, 0x1000)):
    mu.mem_map(base, size)
mu.mem_write(C, code); mu.mem_write(D, data)
W = lambda a, v: mu.mem_write(a, struct.pack('>I', v & 0xffffffff)); R = lambda a: struct.unpack('>I', mu.mem_read(a, 4))[0]
R16 = lambda a: struct.unpack('>h', mu.mem_read(a, 2))[0]
for k in range(len(names)):  # import k: a transition vector at I + 8k to a blr at I + 0x8000 + 4k
    W(I + 8 * k, I + 0x8000 + 4 * k); W(I + 0x8000 + 4 * k, 0x4e800020)
mu.mem_write(STOP, struct.pack('>I', 0x48000000))
log, heap, files, scrap, engine = [], [HEAP], {}, {}, {'token': 0, 'time': 3000000000, 'job': None, 'x': None, 'out': b'',
                                     'places': True, 'at': (300, 200)}
DEVICE, CDM = 0x00dec000, 0x00cd0000  # the cursor device's record; _CursorDeviceDispatch's code
pstr = lambda a: bytes(mu.mem_read(a + 1, mu.mem_read(a, 1)[0]))
def toolbox(uc, addr, size, _):
    name = names[(addr - I - 0x8000) // 4]
    a = [uc.reg_read(UC_PPC_REG_3 + k) for k in range(7)]
    s = lambda v: v - (1 << 32) if v >> 31 else v
    r = 0
    if name == 'NewPtrSysClear':
        r = heap[0]; heap[0] += (a[0] + 15) & ~15; assert heap[0] < HEAP + 0x100000
    elif name == 'Get1Resource':
        assert a[:2] == [0x494e4954, 128]; r = 0x00abc000
    elif name == 'FindFolder':
        assert (s(a[0]), a[1], a[2]) == (-32768, 0x6465736b, 1)
        mu.mem_write(a[3], struct.pack('>h', -5)); W(a[4], 0x777)
    elif name == 'FSMakeFSSpec':
        assert (s(a[0]), a[1]) == (-5, 0x777)
        mu.mem_write(a[3], struct.pack('>hI', -5, 0x777) + bytes(mu.mem_read(a[2], 32)))
        r = 0 if pstr(a[2]) in files else -43 & 0xffff
    elif name == 'FSpCreate':
        files[pstr(a[0] + 6)] = [a[1], a[2], b'', b'', None]; assert s(a[3]) == -1  # creator, type, data, resources, FInfo
    elif name == 'FSpOpenRF':
        assert a[1] == 3 and pstr(a[0] + 6) == engine['open']; mu.mem_write(a[2], struct.pack('>h', 43))
    elif name == 'HSetFInfo':
        assert (s(a[0]), a[1]) == (-5, 0x777); files[pstr(a[2])][4] = bytes(mu.mem_read(a[3], 16))
    elif name == 'FSpOpenDF':
        assert a[1] == 3; mu.mem_write(a[2], struct.pack('>h', 42)); engine['open'] = pstr(a[0] + 6)
    elif name == 'FSWrite':
        assert a[0] in (42, 43); files[engine['open']][2 + a[0] - 42] += bytes(mu.mem_read(a[2], R(a[1])))
    elif name == 'AECreateDesc':
        assert a[0] == 0x7369676e and a[2] == 4 and bytes(mu.mem_read(a[1], 4)) == b'MACS'
    elif name == 'AECreateAppleEvent':
        assert s(a[3]) == -1 and a[4] == 0 and STACK < a[5] < STACK + 0x100000, 'the sixth argument: where the event goes'
    elif name == 'AESend':
        assert (a[2], a[3], s(a[4]), a[5], a[6]) == (0x21, 0, -1, 0, 0), 'seven arguments, in order'
    elif name == 'SameProcess':
        mu.mem_write(a[2], b'\1')
    elif name == 'ZeroScrap':
        scrap.clear()
    elif name == 'PutScrap':
        scrap[a[1]] = bytes(mu.mem_read(a[2], a[0]))
    elif name == 'NewHandleSys':
        r = heap[0]; heap[0] += 16; W(r, 0)
    elif name == 'GetScrap':
        got = scrap.get(a[1])
        if got is None: r = -102 & 0xffffffff
        else:
            W(a[0], heap[0]); mu.mem_write(heap[0], got); heap[0] += (len(got) + 15) & ~15; r = len(got)
    elif name == 'GetScriptVariable':
        assert s(a[0]) == 7 and a[1] in (4, 86), a[:2]
        r = 0 if not engine.get('cyrillic') else 0xff if a[1] == 4 else 321 << 16 | 10
    elif name == 'GetScriptManagerVariable':
        assert a[0] == 18; r = engine.get('system_script', 0)
    elif name == 'FontToScript':
        r = 7 if 300 <= s(a[0] & 0xffff if a[0] < 0x8000 else a[0]) < 400 else 0
    elif name == 'FetchFontInfo':
        assert (a[0] & 0xffff, a[1] & 0xffff, a[2]) == (321, 10, 0), a[:3]
        mu.mem_write(a[3], struct.pack('>hhhh', 9, 3, 11, 1))
    elif name == 'SetDateTime':
        W(0x20c, a[0])
    elif name == 'GetToolTrapAddress' and a[0] == 0xAADB:
        r = CDM
    elif name == 'CallUniversalProc' and a[0] == CDM:  # D0-dispatched Pascal: procedure information, selector, parameters
        if a[2] == 12: assert a[1] == 0x3e8; W(a[3], DEVICE); log.append(('CursorDeviceNewDevice',)); return uc.reg_write(UC_PPC_REG_3, 0)
        assert (a[1], a[2], a[3]) == (0x3fe8, 1, DEVICE), a[:4]
        log.append(('CursorDeviceMoveTo', DEVICE, a[4], a[5])); return uc.reg_write(UC_PPC_REG_3, 0)
    log.append((name,) + tuple(a[:3]))
    uc.reg_write(UC_PPC_REG_3, r)
def hypercall(uc, addr, size, _):
    assert uc.reg_read(UC_PPC_REG_0) == 0x50544147
    op, t, a, b, c = (uc.reg_read(UC_PPC_REG_3 + k) for k in range(5))
    r = [0, t, a, b, c]  # r3, then r4-r7 as the engine leaves them
    x = engine['x']
    if op == 64: log.append(('pulse', t))
    elif op == 65: log.append(('text', t, bytes(mu.mem_read(a, b)).decode()))
    elif op == 32:  # the video probe: this engine knows the agent and has one, and places the cursor (r7)
        r[1], r[2], r[3] = 1, 0, 0x50544300 | 1
        if engine['places']: r[4] = 0x50544350
    elif op == 68:
        assert engine['places']; r[1], r[2] = engine['at']; log.append(('where',))
    elif op == 67: r[1] = engine['time']
    elif op == 0:
        assert (t, a, b) == (0, 3, 8), 'protocol 3; it takes files with their forks'; engine['token'] = r[1] = 0xbeef01; r[2] = 3
    elif t != engine['token']: r[0] = 5
    elif op == 4: log.append(('check',)); r[0] = 5
    elif op == 1:
        assert b == 65536
        if engine['job']:
            mu.mem_write(a, engine['job']); r[1:] = 9, len(engine['job']), 30000; engine['job'] = None
        else: r[0] = 1
    elif op == 2: engine['out'] += bytes(mu.mem_read(b, c))
    elif op == 3: log.append(('finish', a, b))
    elif op == 6:
        if x and not x['begun']:
            x['begun'] = True
            mu.mem_write(a, struct.pack('>Q', len(x['data'])) + hashlib.sha256(x['data']).digest() + struct.pack('>II', x.get('kind', 0), len(x['name'])) + x['name'])
            r[1] = 77
        else: r[0] = 1
    elif op == 7:
        assert a == 77 and b == x['served']; piece = x['data'][b:b + 65536]; mu.mem_write(c, piece); x['served'] += len(piece); r[1] = len(piece)
    elif op == 8:
        x['commit'] = bytes(mu.mem_read(b, 32)); r[0] = 0 if x['commit'] == hashlib.sha256(x['data']).digest() else 3
    elif op == 9:
        x['done'] = (b, bytes(mu.mem_read(c, 64)).split(b'\0')[0])
    else: raise SystemExit('engine: operation %d' % op)
    for k in range(len(r)): uc.reg_write(UC_PPC_REG_3 + k, r[k] & 0xffffffff)
    uc.reg_write(UC_PPC_REG_PC, addr + 4)
mu.hook_add(UC_HOOK_CODE, toolbox, begin=I + 0x8000, end=I + 0x8000 + 4 * len(names))
calls = [at for at in range(0, len(code), 4) if code[at:at + 4] == b'\0\0\x50\x41']
for at in calls: mu.hook_add(UC_HOOK_CODE, hypercall, begin=C + at, end=C + at)
def call(tv, *args):
    for k, a in enumerate(args): mu.reg_write(UC_PPC_REG_3 + k, a)
    mu.reg_write(UC_PPC_REG_2, R(tv + 4)); mu.reg_write(UC_PPC_REG_1, STACK + 0x80000); mu.reg_write(UC_PPC_REG_LR, STOP)
    for k in (13, 14, 31): mu.reg_write(UC_PPC_REG_0 + k, 0x13570000 + k)  # must come back as they went
    mu.emu_start(R(tv), STOP)
    assert mu.reg_read(UC_PPC_REG_2) == R(tv + 4) and mu.reg_read(UC_PPC_REG_1) == STACK + 0x80000
    assert [mu.reg_read(UC_PPC_REG_0 + k) for k in (13, 14, 31)] == [0x13570000 + k for k in (13, 14, 31)]

# startup: the 'INIT' entry
W(0x29a, 0x00456789); W(0x20c, 5); W(0x16a, 1000)
call(D + main)
order = [e[0] for e in log]
print('startup:', order)
assert order == ['text', 'Get1Resource', 'DetachResource', 'SetToolTrapAddress', 'DebugStr', 'GetToolTrapAddress',
                 'SetToolTrapAddress', 'InsXTime', 'PrimeTime', 'NewPtrSysClear', 'SetDateTime',
                 'GetToolTrapAddress', 'CursorDeviceNewDevice', 'InsXTime', 'PrimeTime', 'text'], order
assert log[0][2] == 'started' and log[-1][2] == 'ready' and log[10][1] == engine['time'] and log[9][1] > 0x10000 and log[2][1] == 0x00abc000
stub = R(0x29a); task = log[7][1]
assert D <= stub < D + len(data) and R(0x20c) == engine['time'], 'the filter is ours; the clock is the host\'s'
filt = bytes(mu.mem_read(stub, 26)); rd = struct.unpack('>I', filt[8:12])[0]
assert filt[:8] + filt[12:] == bytes.fromhex('48e7e0c0 4e714eb9 4cdf0307 2f3a0004 4e75 00456789'), filt.hex()
descriptor = bytes(mu.mem_read(rd, 32)); event = struct.unpack('>I', descriptor[20:24])[0]
assert descriptor[:20] == bytes.fromhex('aafe0700 00000000 00000000 00000000 00010004') and R(event + 4) == D
tick = R(R(task + 6) + 20)
ptask = log[13][1]; assert log[14][1:3] == (ptask, -16667 & 0xffffffff) and ptask != task, 'the pointer\'s task, every 16 667 us'
ptick = R(R(ptask + 6) + 20)
# the pointer's task: the cursor to where the engine has the Mac's pointer, once per change, then the next frame
def pointer_task(*moved):
    log.clear(); call(ptick, ptask)
    want = [('where',)] + [('CursorDeviceMoveTo', DEVICE) + m for m in moved] + [('PrimeTime', ptask, -16667 & 0xffffffff)]
    assert [e[:len(w)] for e, w in zip(log, want)] == want and len(log) == len(want), log
pointer_task((300, 200)); pointer_task()
engine['at'] = (301, (-5) & 0xffffffff); pointer_task((301, (-5) & 0xffffffff))

# events: registered, then nothing to do; the pulse keeps the registration alive
def events(n):
    for _ in range(n):
        W(0x16a, R(0x16a) + 10); call(event)
log.clear(); events(3); assert engine['token'] and not log, log
call(tick, task); assert log[:2] == [('pulse', 1), ('check',)] and log[2][:3] == ('PrimeTime', task, 1000) and len(log) == 3, log
# a file of three chunks: the hash the PowerPC code computes is the one hashlib does
payload = bytes((7 * i + (i >> 8)) & 255 for i in range(150001))
engine['x'] = {'data': payload, 'name': b'r\xc3\xa9sum\xc3\xa9.sit', 'begun': False, 'served': 0}
log.clear(); events(12)
x = engine['x']
assert x.get('done') == (0, b'Desktop:r?sum?.sit'), x.get('done')
assert x['commit'] == hashlib.sha256(payload).digest()
assert files == {b'r\x8esum\x8e.sit': [0x53495421, 0x53495444, payload, b'', None]}, list(files)
assert [e[0] for e in log if e[0].startswith('FS') or e[0] in ('FindFolder', 'FlushVol')] == \
    ['FindFolder', 'FSMakeFSSpec', 'FSpCreate', 'FSpOpenDF', 'FSWrite', 'FSWrite', 'FSWrite', 'FSClose', 'FlushVol']
# a file with its forks: the head and 70000 bytes of resources (over a chunk's end), then 3000 of data
resources, body = bytes((5 * i + 1) & 255 for i in range(70000)), bytes((3 * i) & 255 for i in range(3000))
head = b'APPLtest\x20\x00' + bytes(22) + struct.pack('>I', len(resources))
engine['x'] = {'data': head + resources + body, 'name': b'Game', 'kind': 2, 'begun': False, 'served': 0}
log.clear(); events(12)
assert engine['x'].get('done') == (0, b'Desktop:Game') and engine['x']['commit'] == hashlib.sha256(head + resources + body).digest()
assert files[b'Game'] == [0x74657374, 0x4150504c, body, resources, head[:16]], 'creator, type, both forks, the Finder flags'
assert [e[0] for e in log if e[0].startswith(('FS', 'HSet')) or e[0] in ('FindFolder', 'FlushVol')] == \
    ['FindFolder', 'FSMakeFSSpec', 'FSpCreate', 'FSpOpenDF', 'FSpOpenRF', 'FSWrite', 'FSWrite', 'FSWrite', 'HSetFInfo',
     'FSClose', 'FSClose', 'FlushVol'], [e[0] for e in log]
# Shut Down: Apple's seven-argument AESend gets all seven
arg = lambda s: struct.pack('>I', len(s)) + s
engine['job'] = struct.pack('>I', 3) + arg(b'/usr/bin/osascript') + arg(b'-e') + arg(b'tell application "System Events" to shut down')
log.clear(); events(3)
assert ('finish', 9, 0) in log and [e[0] for e in log if e[0].startswith('AE')] == ['AECreateDesc', 'AECreateAppleEvent', 'AESend', 'AEDisposeDesc', 'AEDisposeDesc']
assert [e for e in log if e[0] == 'AECreateAppleEvent'][0][1:3] == (0x666e6472, 0x73687574)
engine['job'] = struct.pack('>I', 1) + arg(b'/bin/ls')
log.clear(); events(3)
assert ('finish', 9, 127) in log and engine['out'] == b'Ptolemy Tools Classic: Mac OS 9 has no such command.\n'
# the clipboard with a Cyrillic Language Kit on a Roman system: Mac OS Cyrillic and a style, then read back by runs
engine['cyrillic'] = True
text = 'Привет, café\n'.encode()
engine['x'] = {'data': text, 'name': b'clipboard', 'begun': False, 'served': 0, 'kind': 1}
log.clear(); events(6)
assert engine['x'].get('done') == (0, b'clipboard'), engine['x'].get('done')
assert scrap[0x54455854] == 'Привет, caf?\r'.encode('mac_cyrillic'), scrap
assert scrap[0x7374796c] == struct.pack('>HIhhhBBh6s', 1, 0, 13, 9, 321, 0, 0, 10, b''), scrap[0x7374796c].hex()
assert [e[0] for e in log].count('TEFromScrap') == 1
scrap[0x54455854] = 'Привет '.encode('mac_cyrillic') + 'café'.encode('mac_roman')
scrap[0x7374796c] = struct.pack('>H', 2) + struct.pack('>IhhhBBh6s', 0, 13, 9, 321, 0, 0, 10, b'') + struct.pack('>IhhhBBh6s', 7, 13, 9, 3, 0, 0, 12, b'')
engine['out'] = b''; engine['job'] = struct.pack('>I', 3) + arg(b'/bin/sh') + arg(b'-c') + arg(b'exec /usr/bin/pbpaste')
log.clear(); events(3)
assert ('finish', 9, 0) in log and engine['out'] == 'Привет café'.encode(), engine['out']
engine['cyrillic'] = False
print('PASS')
