#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Usage: python3 guest/ndrv/test-vbl.py src/display_ndrv.inc   (needs pip install unicorn)
# Runs the display NDRV (src/display_ndrv.inc) in unicorn against mocks of IONDRVSupport: initialize, open (VBL
# service, driver-ist handler, enabler, GEN_INT_CNTL), then the handler as an interrupt would call it; then the
# modes it offers with the engine's HOST_MODE size (hypercall 6, PT_HOST_SCREEN: GitHub #17) and without it.
import re, struct, sys
from unicorn import *
from unicorn.ppc_const import *
src = open(sys.argv[1]).read()
b = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', src.split('{', 1)[1]))
U32 = lambda o: struct.unpack_from('>I', b, o)[0]
secs = [struct.unpack_from('>iIIIIIB', b, 40 + 28 * s) for s in range(3)]
code = b[secs[0][5]:secs[0][5] + secs[0][4]]; data = b[secs[1][5]:secs[1][5] + secs[1][4]]
C, D, M, S, MOCK, STACK = 0x100000, 0x200000, 0x400000, 0x500000, 0x600000, 0x700000
mu = Uc(UC_ARCH_PPC, UC_MODE_PPC32 | UC_MODE_BIG_ENDIAN)
for base in (C, D, M, S, MOCK, STACK):
    mu.mem_map(base, 0x100000)
mu.mem_write(C, code); mu.mem_write(D, data)
W = lambda a, v: mu.mem_write(a, struct.pack('>I', v)); R = lambda a: struct.unpack('>I', mu.mem_read(a, 4))[0]
W(D, C); W(D + 4, D)  # the DoDriverIO TVector
names = ['VSLPrepareCursorForHardwareCursor', 'VSLNewInterruptService', 'VSLDoInterruptService', 'RegistryPropertyGet',
         'GetInterruptFunctions', 'InstallInterruptFunctions', 'enabler', 'stdhandler']
tv = {}
for i, n in enumerate(names):  # each mock: a TVector to its own blr
    stub = MOCK + 0x100 * i; mu.mem_write(stub, struct.pack('>I', 0x4e800020)); W(MOCK + 0x8000 + 8 * i, stub); W(MOCK + 0x8004 + 8 * i, 0)
    tv[stub] = n; tv[n] = MOCK + 0x8000 + 8 * i
for i, n in enumerate(names[:6]):
    W(D + 136 + 4 * i, tv[n])
props = {'address': [0x9800_0000], 'linebytes': [4096], 'width': [1024], 'height': [768], 'depth': [32],
         'AAPL,address': [0xE000_0000, 0xF000_0000], 'assigned-addresses': [0x8200_0010, 0, 0x9800_0000, 0, 0x0800_0000,
                                                                          0x8200_0018, 0, 0x9000_0000, 0, 0x10000],
         'driver-ist': [0xABCD0000, 1, 0xABCD0000, 2]}
log = []; regs = {0x40: 0, 0x44: 0}
def cstr(a):
    s = b''
    while True:
        c = mu.mem_read(a, 1)
        if c == b'\0': return s.decode()
        s += c; a += 1
def hook(uc, addr, size, _):
    n = tv.get(addr)
    if not n: return
    r = [uc.reg_read(UC_PPC_REG_3 + k) for k in range(6)]
    ret = 0
    if n == 'RegistryPropertyGet':
        name = cstr(r[1]); v = props.get(name); log.append(('get', name))
        if v is None: ret = -2538
        else:
            for k, x in enumerate(v): W(r[2] + 4 * k, x)
            W(r[3], 4 * len(v))
    elif n == 'VSLNewInterruptService':
        log.append(('vnew', R(r[0]), hex(r[1]))); W(r[2], 0x5151)
    elif n == 'GetInterruptFunctions':
        log.append(('getint', hex(r[0]), r[1])); W(r[2], 0x77); W(r[3], tv['stdhandler']); W(r[4], tv['enabler']); W(r[5], 0)
    elif n == 'InstallInterruptFunctions':
        log.append(('instint', hex(r[0]), r[1], hex(r[2]), hex(r[3]), r[4], r[5])); global isr_tv; isr_tv = r[3]
    elif n == 'enabler':
        log.append(('enable', hex(r[0]), r[1]))
    elif n == 'VSLDoInterruptService':
        log.append(('vdo', hex(r[0])))
    uc.reg_write(UC_PPC_REG_3, ret & 0xffffffff)
def mmio(uc, access, addr, size, value, _):
    off = addr - 0xF000_0000 if addr >= 0xF000_0000 else None
    if off is None: return
    if access == UC_MEM_WRITE:
        v = value & 0xffffffff  # unicorn reports the value stwbrx stored as the little-endian register sees it
        if off == 0x44: regs[0x44] &= ~v
        else: regs[off] = v
        log.append(('w', hex(off), hex(v)))
    else:
        uc.mem_write(addr, struct.pack('<I', regs.get(off, 0)))  # lwbrx reads it reversed back
mu.mem_map(0xF000_0000, 0x10000)
mu.hook_add(UC_HOOK_CODE, hook, begin=MOCK, end=MOCK + 0x1000)
mu.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, mmio, begin=0xF000_0000, end=0xF000_FFFF)
HOST = [0]  # the engine's answer to hypercall 6 (width << 16 | height), 0: none
def hypercall(uc, pc, size, _):  # .long 0x00005043 with r0 'PTCU' (firmware.c cursor_call): 6 = HOST_MODE's size, 3 = a mode
    assert uc.reg_read(UC_PPC_REG_0) == 0x50544355, hex(pc)
    op = uc.reg_read(UC_PPC_REG_3)
    uc.reg_write(UC_PPC_REG_3, HOST[0] if op == 6 else 0x9800_0000 if op == 3 else 0)
    uc.reg_write(UC_PPC_REG_PC, pc + 4)
for o in range(0, len(code), 4):  # every hypercall site in the code: done here instead of by the CPU
    if struct.unpack_from('>I', code, o)[0] == 0x00005043:
        mu.hook_add(UC_HOOK_CODE, hypercall, begin=C + o, end=C + o)
def call(tvaddr, *args):
    entry, toc = R(tvaddr), R(tvaddr + 4)
    for k, a in enumerate(args): mu.reg_write(UC_PPC_REG_3 + k, a)
    mu.reg_write(UC_PPC_REG_2, toc); mu.reg_write(UC_PPC_REG_1, STACK + 0x80000); mu.reg_write(UC_PPC_REG_LR, S)
    mu.mem_write(S, struct.pack('>I', 0x48000000))  # b . : stop there
    mu.emu_start(entry, S)
    return mu.reg_read(UC_PPC_REG_3)
info = M; mu.mem_write(info, struct.pack('>H4I', 7, 0x11, 0x22, 0x33, 0x44))  # DriverInitInfo: refNum, RegEntryID
print('initialize ->', call(D, 0, 0, info, 7, 0)); print('open ->', call(D, 0, 0, info, 0, 0))
for e in log: print(' ', e)
assert ('vnew', 0x11, '0x76626c20') in log and any(e[0] == 'instint' and e[1] == '0xabcd0000' and e[2] == 1 for e in log)
assert ('enable', '0xabcd0000', 1) in log and regs[0x40] & 1, 'enabled'
log.clear(); regs[0x44] = 1
print('interrupt ->', call(isr_tv, 0xABCD0000, 1, D, 1)); print(' ', log)
assert ('vdo', '0x5151') in log and regs[0x44] == 0
log.clear(); regs[0x44] = 0
print('interrupt, nothing pending ->', call(isr_tv, 0xABCD0000, 1, D, 1)); print(' ', log)
assert not any(e[0] == 'vdo' for e in log)
print('close ->', call(D, 0, 0, info, 1, 0), 'GEN_INT_CNTL', regs[0x40]); assert not regs[0x40] & 1
def modes(host):  # open with the engine telling `host`, then cscGetNextResolution from the start
    HOST[0] = host; call(D, 0, 0, info, 0, 0); out = []; prev = 0
    for _ in range(40):
        pb, cmd = M + 0x100, M + 0x200
        mu.mem_write(pb, struct.pack('>IIII', prev, 0, 0, 0)); mu.mem_write(cmd, bytes(0x20))
        mu.mem_write(cmd + 0x1a, struct.pack('>HI', 17, pb))
        assert call(D, 0, 0, cmd, 5, 0) == 0
        prev = R(pb + 4)
        if prev == 0xfffffffd: return out
        out.append((prev, R(pb + 8), R(pb + 12)))
    raise AssertionError('no end of the list')
plain, wide = modes(0), modes(1472 << 16 | 924)
print('modes, boot 1024x768:', [(w, h) for _, w, h in plain]); print('  with 1472x924 from the engine:', [(w, h) for _, w, h in wide])
assert (118, 1472, 924) in wide and (1440, 900) in [(w, h) for _, w, h in wide] and all(m != 118 for m, _, _ in plain)
assert all(w <= 1024 and h <= 768 for _, w, h in plain) and modes(1024 << 16 | 768) == plain, 'HOST_MODE: only a size other than the boot mode'
print('PASS')
