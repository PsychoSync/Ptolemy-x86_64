/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Minimal zero-dependency x86_64 machine code emitter (GPR ALU, MOVBE, control flow, SSE2 scalar FP). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

enum {
    X64_RAX = 0,
    X64_RCX = 1,
    X64_RDX = 2,
    X64_RBX = 3,
    X64_RSP = 4,
    X64_RBP = 5,
    X64_RSI = 6,
    X64_RDI = 7,
    X64_R8 = 8,
    X64_R9 = 9,
    X64_R10 = 10,
    X64_R11 = 11,
    X64_R12 = 12,
    X64_R13 = 13,
    X64_R14 = 14,
    X64_R15 = 15
};

enum {
    X64_XMM0 = 0,
    X64_XMM1 = 1,
    X64_XMM2 = 2,
    X64_XMM3 = 3,
    X64_XMM4 = 4,
    X64_XMM5 = 5,
    X64_XMM6 = 6,
    X64_XMM7 = 7,
    X64_XMM8 = 8,
    X64_XMM9 = 9,
    X64_XMM10 = 10,
    X64_XMM11 = 11,
    X64_XMM12 = 12,
    X64_XMM13 = 13,
    X64_XMM14 = 14,
    X64_XMM15 = 15
};

enum {
    X64_CC_O = 0x0,
    X64_CC_NO = 0x1,
    X64_CC_B = 0x2,
    X64_CC_C = 0x2,
    X64_CC_NAE = 0x2,
    X64_CC_AE = 0x3,
    X64_CC_NC = 0x3,
    X64_CC_NB = 0x3,
    X64_CC_E = 0x4,
    X64_CC_Z = 0x4,
    X64_CC_NE = 0x5,
    X64_CC_NZ = 0x5,
    X64_CC_BE = 0x6,
    X64_CC_NA = 0x6,
    X64_CC_A = 0x7,
    X64_CC_NBE = 0x7,
    X64_CC_S = 0x8,
    X64_CC_NS = 0x9,
    X64_CC_P = 0xA,
    X64_CC_NP = 0xB,
    X64_CC_L = 0xC,
    X64_CC_NGE = 0xC,
    X64_CC_GE = 0xD,
    X64_CC_NL = 0xD,
    X64_CC_LE = 0xE,
    X64_CC_NG = 0xE,
    X64_CC_G = 0xF,
    X64_CC_NLE = 0xF
};

typedef struct {
    uint8_t *buf;
    uint8_t *p;
    uint8_t *end;
    int overflow;
    int has_movbe;
    int has_ssse3;
    int has_sse41;
    int has_fma3;
} X64Buf;

static inline int x64_cpu_has_movbe(void) {
#if defined(__x86_64__)
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx))
        return (int)((ecx >> 22) & 1u);
#endif
    return 0;
}

static inline int x64_cpu_has_ssse3(void) {
#if defined(__x86_64__)
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx))
        return (int)((ecx >> 9) & 1u);
#endif
    return 0;
}

static inline int x64_cpu_has_sse41(void) {
#if defined(__x86_64__)
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx))
        return (int)((ecx >> 19) & 1u);
#endif
    return 0;
}

static inline int x64_cpu_has_fma3(void) {
#if defined(__x86_64__)
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        const unsigned need = (1u << 12) | (1u << 27) | (1u << 28); /* FMA | OSXSAVE | AVX */
        return (ecx & need) == need;
    }
#endif
    return 0;
}

static inline void x64_buf_init(X64Buf *b, void *mem, size_t cap) {
    b->buf = (uint8_t *)mem;
    b->p = (uint8_t *)mem;
    b->end = (uint8_t *)mem + cap;
    b->overflow = 0;
    b->has_movbe = x64_cpu_has_movbe();
    b->has_ssse3 = x64_cpu_has_ssse3();
    b->has_sse41 = x64_cpu_has_sse41();
    b->has_fma3 = x64_cpu_has_fma3();
}

static inline size_t x64_pos(const X64Buf *b) {
    return (size_t)(b->p - b->buf);
}

static inline void x64_emit8(X64Buf *b, uint8_t v) {
    if (b->p < b->end)
        *b->p++ = v;
    else
        b->overflow = 1;
}

static inline void x64_emit16(X64Buf *b, uint16_t v) {
    if ((size_t)(b->end - b->p) >= 2) {
        memcpy(b->p, &v, 2);
        b->p += 2;
    } else
        b->overflow = 1;
}

static inline void x64_emit32(X64Buf *b, uint32_t v) {
    if ((size_t)(b->end - b->p) >= 4) {
        memcpy(b->p, &v, 4);
        b->p += 4;
    } else
        b->overflow = 1;
}

static inline void x64_emit64(X64Buf *b, uint64_t v) {
    if ((size_t)(b->end - b->p) >= 8) {
        memcpy(b->p, &v, 8);
        b->p += 8;
    } else
        b->overflow = 1;
}

static inline void x64_rex_force(X64Buf *b, int w, int r, int x, int base, int force) {
    uint8_t v = 0x40u | ((w ? 1u : 0u) << 3) | (((unsigned)(r >> 3) & 1u) << 2) |
                (((unsigned)(x >> 3) & 1u) << 1) | ((unsigned)(base >> 3) & 1u);
    if (force || v != 0x40u)
        x64_emit8(b, v);
}

static inline void x64_rex(X64Buf *b, int w, int r, int x, int base) {
    x64_rex_force(b, w, r, x, base, 0);
}

static inline void x64_modrm_rr(X64Buf *b, int reg, int rm) {
    x64_emit8(b, (uint8_t)(0xC0u | ((reg & 7) << 3) | (rm & 7)));
}

static inline void x64_modrm_mem(X64Buf *b, int reg, int base, int32_t disp) {
    int r7 = reg & 7, b7 = base & 7;
    if (disp == 0 && b7 != 5) {
        x64_emit8(b, (uint8_t)((r7 << 3) | b7));
        if (b7 == 4)
            x64_emit8(b, 0x24);
    } else if (disp >= -128 && disp <= 127) {
        x64_emit8(b, (uint8_t)(0x40u | (r7 << 3) | b7));
        if (b7 == 4)
            x64_emit8(b, 0x24);
        x64_emit8(b, (uint8_t)(int8_t)disp);
    } else {
        x64_emit8(b, (uint8_t)(0x80u | (r7 << 3) | b7));
        if (b7 == 4)
            x64_emit8(b, 0x24);
        x64_emit32(b, (uint32_t)disp);
    }
}

/* [base + index*(1<<scale_log2) + disp]; index must not be X64_RSP. */
static inline void x64_modrm_sib(X64Buf *b, int reg, int base, int index, int scale_log2, int32_t disp) {
    int r7 = reg & 7, b7 = base & 7, i7 = index & 7;
    uint8_t sib = (uint8_t)(((scale_log2 & 3) << 6) | (i7 << 3) | b7);
    if (disp == 0 && b7 != 5) {
        x64_emit8(b, (uint8_t)((r7 << 3) | 4));
        x64_emit8(b, sib);
    } else if (disp >= -128 && disp <= 127) {
        x64_emit8(b, (uint8_t)(0x40u | (r7 << 3) | 4));
        x64_emit8(b, sib);
        x64_emit8(b, (uint8_t)(int8_t)disp);
    } else {
        x64_emit8(b, (uint8_t)(0x80u | (r7 << 3) | 4));
        x64_emit8(b, sib);
        x64_emit32(b, (uint32_t)disp);
    }
}

/* --- Control flow --- */
static inline void x64_nop(X64Buf *b) {
    x64_emit8(b, 0x90);
}

static inline void x64_ret(X64Buf *b) {
    x64_emit8(b, 0xC3);
}

static inline void x64_vmcall(X64Buf *b) {
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x01);
    x64_emit8(b, 0xC1);
}

/* invpcid r64(type), m128 [base + disp] (66 0F 38 82 /r; operand size is fixed at 64 bits) */
static inline void x64_invpcid(X64Buf *b, int type_reg, int base, int32_t disp) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, type_reg, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x38);
    x64_emit8(b, 0x82);
    x64_modrm_mem(b, type_reg, base, disp);
}

/* test al, imm8 */
static inline void x64_test_al_i8(X64Buf *b, uint8_t imm) {
    x64_emit8(b, 0xA8);
    x64_emit8(b, imm);
}

static inline void x64_push_r64(X64Buf *b, int r) {
    if (r >= 8)
        x64_emit8(b, 0x41);
    x64_emit8(b, (uint8_t)(0x50 + (r & 7)));
}

static inline void x64_pop_r64(X64Buf *b, int r) {
    if (r >= 8)
        x64_emit8(b, 0x41);
    x64_emit8(b, (uint8_t)(0x58 + (r & 7)));
}

static inline size_t x64_jmp_rel32(X64Buf *b) {
    x64_emit8(b, 0xE9);
    size_t off = x64_pos(b);
    x64_emit32(b, 0);
    return off;
}

static inline void x64_jmp_to(X64Buf *b, const void *target) {
    x64_emit8(b, 0xE9);
    int64_t diff = (const uint8_t *)target - (b->p + 4);
    x64_emit32(b, (uint32_t)(int32_t)diff);
}

static inline size_t x64_jcc_rel32(X64Buf *b, int cc) {
    x64_emit8(b, 0x0F);
    x64_emit8(b, (uint8_t)(0x80 + (cc & 15)));
    size_t off = x64_pos(b);
    x64_emit32(b, 0);
    return off;
}

static inline size_t x64_jcc_rel8(X64Buf *b, int cc, int8_t rel) {
    x64_emit8(b, (uint8_t)(0x70 + (cc & 15)));
    size_t off = x64_pos(b);
    x64_emit8(b, (uint8_t)rel);
    return off;
}

static inline void x64_patch_rel32(X64Buf *b, size_t disp_off, const void *target) {
    uint8_t *dp = b->buf + disp_off;
    int32_t rel = (int32_t)((const uint8_t *)target - (dp + 4));
    memcpy(dp, &rel, 4);
}

static inline void x64_patch_rel8(X64Buf *b, size_t disp_off, const void *target) {
    uint8_t *dp = b->buf + disp_off;
    intptr_t rel = (const uint8_t *)target - (dp + 1);
    if (rel < -128 || rel > 127)
        b->overflow = 1;
    *dp = (uint8_t)(int8_t)rel;
}

static inline void x64_jmp_r64(X64Buf *b, int r) {
    x64_rex(b, 0, 0, 0, r);
    x64_emit8(b, 0xFF);
    x64_modrm_rr(b, 4, r);
}

static inline void x64_jmp_m64(X64Buf *b, int base, int32_t disp) {
    x64_rex(b, 0, 0, 0, base);
    x64_emit8(b, 0xFF);
    x64_modrm_mem(b, 4, base, disp);
}

static inline void x64_jmp_sib64(X64Buf *b, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, 0, idx, base);
    x64_emit8(b, 0xFF);
    x64_modrm_sib(b, 4, base, idx, scale, disp);
}

static inline void x64_vzeroupper(X64Buf *b);

static inline void x64_call_r64(X64Buf *b, int r) {
    if (b->has_fma3)
        x64_vzeroupper(b);
    x64_rex(b, 0, 0, 0, r);
    x64_emit8(b, 0xFF);
    x64_modrm_rr(b, 2, r);
}

static inline void x64_call_to(X64Buf *b, const void *target) {
    x64_emit8(b, 0xE8);
    int64_t diff = (const uint8_t *)target - (b->p + 4);
    x64_emit32(b, (uint32_t)(int32_t)diff);
}

static inline void x64_mov_cr3_r64(X64Buf *b, int src) {
    x64_rex(b, 0, 3, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x22);
    x64_modrm_rr(b, 3, src);
}

/* --- Data movement --- */
static inline void x64_mov_rr32(X64Buf *b, int dst, int src) {
    if (dst == src) {
        /* 32-bit self-mov zero-extends into 64-bit register, keep explicit if requested via zext alias */
    }
    x64_rex(b, 0, src, 0, dst);
    x64_emit8(b, 0x89);
    x64_modrm_rr(b, src, dst);
}

static inline void x64_mov_rr64(X64Buf *b, int dst, int src) {
    if (dst == src)
        return;
    x64_rex(b, 1, src, 0, dst);
    x64_emit8(b, 0x89);
    x64_modrm_rr(b, src, dst);
}

static inline void x64_mov_ri32(X64Buf *b, int dst, uint32_t imm) {
    x64_rex(b, 0, 0, 0, dst);
    x64_emit8(b, (uint8_t)(0xB8 + (dst & 7)));
    x64_emit32(b, imm);
}

static inline void x64_mov_ri64(X64Buf *b, int dst, uint64_t imm) {
    if (imm <= 0xFFFFFFFFull) {
        x64_mov_ri32(b, dst, (uint32_t)imm);
        return;
    }
    if ((int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
        x64_rex(b, 1, 0, 0, dst);
        x64_emit8(b, 0xC7);
        x64_modrm_rr(b, 0, dst);
        x64_emit32(b, (uint32_t)(int32_t)(int64_t)imm);
        return;
    }
    x64_rex(b, 1, 0, 0, dst);
    x64_emit8(b, (uint8_t)(0xB8 + (dst & 7)));
    x64_emit64(b, imm);
}

static inline void x64_mov_rm32(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x8B);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_mov_rm64(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 1, dst, 0, base);
    x64_emit8(b, 0x8B);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_mov_mr32(X64Buf *b, int base, int32_t disp, int src) {
    x64_rex(b, 0, src, 0, base);
    x64_emit8(b, 0x89);
    x64_modrm_mem(b, src, base, disp);
}

static inline void x64_mov_mr64(X64Buf *b, int base, int32_t disp, int src) {
    x64_rex(b, 1, src, 0, base);
    x64_emit8(b, 0x89);
    x64_modrm_mem(b, src, base, disp);
}

static inline void x64_mov_mr8(X64Buf *b, int base, int32_t disp, int src) {
    x64_rex_force(b, 0, src, 0, base, src >= 4 && src <= 7);
    x64_emit8(b, 0x88);
    x64_modrm_mem(b, src, base, disp);
}

static inline void x64_mov_mr16(X64Buf *b, int base, int32_t disp, int src) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, src, 0, base);
    x64_emit8(b, 0x89);
    x64_modrm_mem(b, src, base, disp);
}

static inline void x64_mov_mi32(X64Buf *b, int base, int32_t disp, uint32_t imm) {
    x64_rex(b, 0, 0, 0, base);
    x64_emit8(b, 0xC7);
    x64_modrm_mem(b, 0, base, disp);
    x64_emit32(b, imm);
}

static inline void x64_mov_mi64(X64Buf *b, int base, int32_t disp, int32_t imm32) {
    x64_rex(b, 1, 0, 0, base);
    x64_emit8(b, 0xC7);
    x64_modrm_mem(b, 0, base, disp);
    x64_emit32(b, (uint32_t)imm32);
}

static inline void x64_mov_sib_rm32(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, dst, idx, base);
    x64_emit8(b, 0x8B);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_mov_sib_rm64(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 1, dst, idx, base);
    x64_emit8(b, 0x8B);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_mov_sib_mr8(X64Buf *b, int base, int idx, int scale, int32_t disp, int src) {
    x64_rex_force(b, 0, src, idx, base, src >= 4 && src <= 7);
    x64_emit8(b, 0x88);
    x64_modrm_sib(b, src, base, idx, scale, disp);
}

static inline void x64_mov_sib_mr16(X64Buf *b, int base, int idx, int scale, int32_t disp, int src) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, src, idx, base);
    x64_emit8(b, 0x89);
    x64_modrm_sib(b, src, base, idx, scale, disp);
}

static inline void x64_mov_sib_mr32(X64Buf *b, int base, int idx, int scale, int32_t disp, int src) {
    x64_rex(b, 0, src, idx, base);
    x64_emit8(b, 0x89);
    x64_modrm_sib(b, src, base, idx, scale, disp);
}

static inline void x64_mov_sib_mr64(X64Buf *b, int base, int idx, int scale, int32_t disp, int src) {
    x64_rex(b, 1, src, idx, base);
    x64_emit8(b, 0x89);
    x64_modrm_sib(b, src, base, idx, scale, disp);
}

static inline void x64_movzx_r32_r8(X64Buf *b, int dst, int src) {
    x64_rex_force(b, 0, dst, 0, src, src >= 4 && src <= 7);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB6);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_movzx_r32_r16(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB7);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_movzx_r32_m8(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB6);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_movzx_r32_m16(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB7);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_movsx_r32_m16(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBF);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_movzx_r32_sib8(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, dst, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB6);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_movzx_r32_sib16(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, dst, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB7);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_movsx_r32_r8(X64Buf *b, int dst, int src) {
    x64_rex_force(b, 0, dst, 0, src, src >= 4 && src <= 7);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBE);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_movsx_r32_r16(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBF);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_movsx_r32_sib16(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, dst, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBF);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_movsxd_r64_r32(X64Buf *b, int dst, int src) {
    x64_rex(b, 1, dst, 0, src);
    x64_emit8(b, 0x63);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_lea_rm64(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 1, dst, 0, base);
    x64_emit8(b, 0x8D);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_lea_sib64(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 1, dst, idx, base);
    x64_emit8(b, 0x8D);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_lea_sib32(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, dst, idx, base);
    x64_emit8(b, 0x8D);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

/* lea r32, [base + disp]: 32-bit wrapping add without touching EFLAGS */
static inline void x64_lea_rm32(X64Buf *b, int dst, int base, int32_t disp) {
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x8D);
    x64_modrm_mem(b, dst, base, disp);
}

/* --- ALU helpers (opcodes: ADD=0, OR=1, ADC=2, SBB=3, AND=4, SUB=5, XOR=6, CMP=7) --- */
enum {
    X64_OP_ADD = 0,
    X64_OP_OR = 1,
    X64_OP_ADC = 2,
    X64_OP_SBB = 3,
    X64_OP_AND = 4,
    X64_OP_SUB = 5,
    X64_OP_XOR = 6,
    X64_OP_CMP = 7
};

static inline void x64_alu_rr(X64Buf *b, int op, int is64, int dst, int src) {
    x64_rex(b, is64, src, 0, dst);
    x64_emit8(b, (uint8_t)((op << 3) | 1));
    x64_modrm_rr(b, src, dst);
}

static inline void x64_alu_ri(X64Buf *b, int op, int is64, int dst, int32_t imm) {
    x64_rex(b, is64, 0, 0, dst);
    if (imm >= -128 && imm <= 127) {
        x64_emit8(b, 0x83);
        x64_modrm_rr(b, op, dst);
        x64_emit8(b, (uint8_t)(int8_t)imm);
    } else {
        x64_emit8(b, 0x81);
        x64_modrm_rr(b, op, dst);
        x64_emit32(b, (uint32_t)imm);
    }
}

static inline void x64_alu_rm(X64Buf *b, int op, int is64, int dst, int base, int32_t disp) {
    x64_rex(b, is64, dst, 0, base);
    x64_emit8(b, (uint8_t)((op << 3) | 3));
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_alu_mr(X64Buf *b, int op, int is64, int base, int32_t disp, int src) {
    x64_rex(b, is64, src, 0, base);
    x64_emit8(b, (uint8_t)((op << 3) | 1));
    x64_modrm_mem(b, src, base, disp);
}

static inline void x64_alu_mi(X64Buf *b, int op, int is64, int base, int32_t disp, int32_t imm) {
    x64_rex(b, is64, 0, 0, base);
    if (imm >= -128 && imm <= 127) {
        x64_emit8(b, 0x83);
        x64_modrm_mem(b, op, base, disp);
        x64_emit8(b, (uint8_t)(int8_t)imm);
    } else {
        x64_emit8(b, 0x81);
        x64_modrm_mem(b, op, base, disp);
        x64_emit32(b, (uint32_t)imm);
    }
}

static inline void x64_alu_sib_rm64(X64Buf *b, int op, int dst, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 1, dst, idx, base);
    x64_emit8(b, (uint8_t)((op << 3) | 3));
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

#define X64_DEF_ALU(name, op)                                                                                \
    static inline void x64_##name##_rr32(X64Buf *b, int d, int s) { x64_alu_rr(b, op, 0, d, s); }            \
    static inline void x64_##name##_rr64(X64Buf *b, int d, int s) { x64_alu_rr(b, op, 1, d, s); }            \
    static inline void x64_##name##_ri32(X64Buf *b, int d, int32_t i) { x64_alu_ri(b, op, 0, d, i); }        \
    static inline void x64_##name##_ri64(X64Buf *b, int d, int32_t i) { x64_alu_ri(b, op, 1, d, i); }        \
    static inline void x64_##name##_rm32(X64Buf *b, int d, int p, int32_t o) { x64_alu_rm(b, op, 0, d, p, o); } \
    static inline void x64_##name##_rm64(X64Buf *b, int d, int p, int32_t o) { x64_alu_rm(b, op, 1, d, p, o); } \
    static inline void x64_##name##_mr32(X64Buf *b, int p, int32_t o, int s) { x64_alu_mr(b, op, 0, p, o, s); } \
    static inline void x64_##name##_mr64(X64Buf *b, int p, int32_t o, int s) { x64_alu_mr(b, op, 1, p, o, s); } \
    static inline void x64_##name##_mi32(X64Buf *b, int p, int32_t o, int32_t i) { x64_alu_mi(b, op, 0, p, o, i); } \
    static inline void x64_##name##_mi64(X64Buf *b, int p, int32_t o, int32_t i) { x64_alu_mi(b, op, 1, p, o, i); }

X64_DEF_ALU(add, X64_OP_ADD)
X64_DEF_ALU(or, X64_OP_OR)
X64_DEF_ALU(adc, X64_OP_ADC)
X64_DEF_ALU(sbb, X64_OP_SBB)
X64_DEF_ALU(and, X64_OP_AND)
X64_DEF_ALU(sub, X64_OP_SUB)
X64_DEF_ALU(xor, X64_OP_XOR)
X64_DEF_ALU(cmp, X64_OP_CMP)

static inline void x64_test_rr32(X64Buf *b, int d, int s) {
    x64_rex(b, 0, s, 0, d);
    x64_emit8(b, 0x85);
    x64_modrm_rr(b, s, d);
}

static inline void x64_test_rr64(X64Buf *b, int d, int s) {
    x64_rex(b, 1, s, 0, d);
    x64_emit8(b, 0x85);
    x64_modrm_rr(b, s, d);
}

static inline void x64_test_ri32(X64Buf *b, int d, uint32_t imm) {
    x64_rex(b, 0, 0, 0, d);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 0, d);
    x64_emit32(b, imm);
}

static inline void x64_test_mi32(X64Buf *b, int base, int32_t disp, uint32_t imm) {
    x64_rex(b, 0, 0, 0, base);
    x64_emit8(b, 0xF7);
    x64_modrm_mem(b, 0, base, disp);
    x64_emit32(b, imm);
}

static inline void x64_not_r32(X64Buf *b, int r) {
    x64_rex(b, 0, 0, 0, r);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 2, r);
}

static inline void x64_not_r64(X64Buf *b, int r) {
    x64_rex(b, 1, 0, 0, r);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 2, r);
}

static inline void x64_neg_r32(X64Buf *b, int r) {
    x64_rex(b, 0, 0, 0, r);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 3, r);
}

static inline void x64_neg_r64(X64Buf *b, int r) {
    x64_rex(b, 1, 0, 0, r);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 3, r);
}

/* --- Multiply / Divide --- */
static inline void x64_imul_rr32(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAF);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_imul_rr64(X64Buf *b, int dst, int src) {
    x64_rex(b, 1, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAF);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_imul_rri32(X64Buf *b, int dst, int src, int32_t imm) {
    x64_rex(b, 0, dst, 0, src);
    if (imm >= -128 && imm <= 127) {
        x64_emit8(b, 0x6B);
        x64_modrm_rr(b, dst, src);
        x64_emit8(b, (uint8_t)(int8_t)imm);
    } else {
        x64_emit8(b, 0x69);
        x64_modrm_rr(b, dst, src);
        x64_emit32(b, (uint32_t)imm);
    }
}

static inline void x64_mul_r32(X64Buf *b, int src) {
    x64_rex(b, 0, 0, 0, src);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 4, src);
}

static inline void x64_mul_rm64(X64Buf *b, int base, int32_t disp) {
    x64_rex(b, 1, 0, 0, base);
    x64_emit8(b, 0xF7);
    x64_modrm_mem(b, 4, base, disp);
}

static inline void x64_rdtsc(X64Buf *b) {
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x31);
}

static inline void x64_imul_r32(X64Buf *b, int src) {
    x64_rex(b, 0, 0, 0, src);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 5, src);
}

static inline void x64_div_r32(X64Buf *b, int src) {
    x64_rex(b, 0, 0, 0, src);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 6, src);
}

static inline void x64_idiv_r32(X64Buf *b, int src) {
    x64_rex(b, 0, 0, 0, src);
    x64_emit8(b, 0xF7);
    x64_modrm_rr(b, 7, src);
}

static inline void x64_cdq(X64Buf *b) {
    x64_emit8(b, 0x99);
}

/* --- Shifts / Rotates / Bit ops --- */
enum {
    X64_SH_ROL = 0,
    X64_SH_ROR = 1,
    X64_SH_SHL = 4,
    X64_SH_SHR = 5,
    X64_SH_SAR = 7
};

static inline void x64_shift_ri(X64Buf *b, int op, int is64, int dst, uint8_t imm) {
    x64_rex(b, is64, 0, 0, dst);
    if (imm == 1) {
        x64_emit8(b, 0xD1);
        x64_modrm_rr(b, op, dst);
    } else {
        x64_emit8(b, 0xC1);
        x64_modrm_rr(b, op, dst);
        x64_emit8(b, imm);
    }
}

static inline void x64_shift_rcl(X64Buf *b, int op, int is64, int dst) {
    x64_rex(b, is64, 0, 0, dst);
    x64_emit8(b, 0xD3);
    x64_modrm_rr(b, op, dst);
}

#define X64_DEF_SHIFT(name, op)                                                                         \
    static inline void x64_##name##_ri32(X64Buf *b, int d, uint8_t i) { x64_shift_ri(b, op, 0, d, i); } \
    static inline void x64_##name##_ri64(X64Buf *b, int d, uint8_t i) { x64_shift_ri(b, op, 1, d, i); } \
    static inline void x64_##name##_cl32(X64Buf *b, int d) { x64_shift_rcl(b, op, 0, d); }              \
    static inline void x64_##name##_cl64(X64Buf *b, int d) { x64_shift_rcl(b, op, 1, d); }

X64_DEF_SHIFT(rol, X64_SH_ROL)
X64_DEF_SHIFT(ror, X64_SH_ROR)
X64_DEF_SHIFT(shl, X64_SH_SHL)
X64_DEF_SHIFT(shr, X64_SH_SHR)
X64_DEF_SHIFT(sar, X64_SH_SAR)

static inline void x64_rol_ri16(X64Buf *b, int dst, uint8_t imm) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, 0, 0, dst);
    x64_emit8(b, 0xC1);
    x64_modrm_rr(b, 0, dst);
    x64_emit8(b, imm);
}

static inline void x64_shld_r32_imm(X64Buf *b, int dst, int src, uint8_t imm) {
    x64_rex(b, 0, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xA4);
    x64_modrm_rr(b, src, dst);
    x64_emit8(b, imm);
}

static inline void x64_shld_r32_cl(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xA5);
    x64_modrm_rr(b, src, dst);
}

static inline void x64_shld_r64_cl(X64Buf *b, int dst, int src) {
    x64_rex(b, 1, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xA5);
    x64_modrm_rr(b, src, dst);
}

static inline void x64_shrd_r32_imm(X64Buf *b, int dst, int src, uint8_t imm) {
    x64_rex(b, 0, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAC);
    x64_modrm_rr(b, src, dst);
    x64_emit8(b, imm);
}

static inline void x64_shrd_r32_cl(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAD);
    x64_modrm_rr(b, src, dst);
}

static inline void x64_shrd_r64_cl(X64Buf *b, int dst, int src) {
    x64_rex(b, 1, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAD);
    x64_modrm_rr(b, src, dst);
}

static inline void x64_shrd_r64_imm(X64Buf *b, int dst, int src, uint8_t imm) {
    x64_rex(b, 1, src, 0, dst);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAC);
    x64_modrm_rr(b, src, dst);
    x64_emit8(b, imm);
}

static inline void x64_bsf_rr32(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBC);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_bsf_rr64(X64Buf *b, int dst, int src) {
    x64_rex(b, 1, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBC);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_bsr_rr32(X64Buf *b, int dst, int src) {
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBD);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_lzcnt_rr32(X64Buf *b, int dst, int src) {
    x64_emit8(b, 0xF3);
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xBD);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_bswap32(X64Buf *b, int r) {
    x64_rex(b, 0, 0, 0, r);
    x64_emit8(b, 0x0F);
    x64_emit8(b, (uint8_t)(0xC8 + (r & 7)));
}

static inline void x64_bswap64(X64Buf *b, int r) {
    x64_rex(b, 1, 0, 0, r);
    x64_emit8(b, 0x0F);
    x64_emit8(b, (uint8_t)(0xC8 + (r & 7)));
}

static inline void x64_mfence(X64Buf *b) {
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAE);
    x64_emit8(b, 0xF0);
}

static inline void x64_lfence(X64Buf *b) {
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAE);
    x64_emit8(b, 0xE8);
}

static inline void x64_sfence(X64Buf *b) {
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAE);
    x64_emit8(b, 0xF8);
}

/* Compares EAX against [base + disp]; if equal stores src, ZF=1 on match. */
static inline void x64_lock_cmpxchg_mr32(X64Buf *b, int base, int32_t disp, int src) {
    x64_emit8(b, 0xF0);
    x64_rex(b, 0, src, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB1);
    x64_modrm_mem(b, src, base, disp);
}

/* Compares EAX against [base + idx*(1<<scale) + disp]; if equal stores src, ZF=1 on match. */
static inline void x64_lock_cmpxchg_sib32(X64Buf *b, int base, int idx, int scale, int32_t disp, int src) {
    x64_emit8(b, 0xF0);
    x64_rex(b, 0, src, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xB1);
    x64_modrm_sib(b, src, base, idx, scale, disp);
}

static inline void x64_cmovcc_rr32(X64Buf *b, int cc, int dst, int src) {
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, (uint8_t)(0x40 + (cc & 15)));
    x64_modrm_rr(b, dst, src);
}

static inline void x64_cmovcc_rr64(X64Buf *b, int cc, int dst, int src) {
    x64_rex(b, 1, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, (uint8_t)(0x40 + (cc & 15)));
    x64_modrm_rr(b, dst, src);
}

static inline void x64_setcc_r8(X64Buf *b, int cc, int r) {
    x64_rex_force(b, 0, 0, 0, r, r >= 4 && r <= 7);
    x64_emit8(b, 0x0F);
    x64_emit8(b, (uint8_t)(0x90 + (cc & 15)));
    x64_modrm_rr(b, 0, r);
}

/* --- Big-endian MOVBE memory ops (with bswap fallback when !b->has_movbe) --- */
static inline void x64_movbe_load32(X64Buf *b, int dst, int base, int32_t disp) {
    if (b->has_movbe) {
        x64_rex(b, 0, dst, 0, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_mem(b, dst, base, disp);
    } else {
        x64_mov_rm32(b, dst, base, disp);
        x64_bswap32(b, dst);
    }
}

static inline void x64_movbe_load32_sib(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    if (b->has_movbe) {
        x64_rex(b, 0, dst, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_sib(b, dst, base, idx, scale, disp);
    } else {
        x64_mov_sib_rm32(b, dst, base, idx, scale, disp);
        x64_bswap32(b, dst);
    }
}

static inline void x64_movbe_load64_sib(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    if (b->has_movbe) {
        x64_rex(b, 1, dst, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_sib(b, dst, base, idx, scale, disp);
    } else {
        x64_mov_sib_rm64(b, dst, base, idx, scale, disp);
        x64_bswap64(b, dst);
    }
}

static inline void x64_movbe_load16u_sib(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    if (b->has_movbe) {
        x64_emit8(b, 0x66);
        x64_rex(b, 0, dst, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_sib(b, dst, base, idx, scale, disp);
        x64_movzx_r32_r16(b, dst, dst);
    } else {
        x64_movzx_r32_sib16(b, dst, base, idx, scale, disp);
        x64_rol_ri16(b, dst, 8);
    }
}

static inline void x64_movbe_load16s_sib(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    if (b->has_movbe) {
        x64_emit8(b, 0x66);
        x64_rex(b, 0, dst, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_sib(b, dst, base, idx, scale, disp);
        x64_movsx_r32_r16(b, dst, dst);
    } else {
        x64_movzx_r32_sib16(b, dst, base, idx, scale, disp);
        x64_rol_ri16(b, dst, 8);
        x64_movsx_r32_r16(b, dst, dst);
    }
}

static inline void x64_movbe_store16_sib(X64Buf *b, int base, int idx, int scale, int32_t disp, int src, int tmp) {
    if (b->has_movbe) {
        x64_emit8(b, 0x66);
        x64_rex(b, 0, src, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF1);
        x64_modrm_sib(b, src, base, idx, scale, disp);
    } else {
        x64_movzx_r32_r16(b, tmp, src);
        x64_rol_ri16(b, tmp, 8);
        x64_mov_sib_mr16(b, base, idx, scale, disp, tmp);
    }
}

static inline void x64_movbe_store32_sib(X64Buf *b, int base, int idx, int scale, int32_t disp, int src, int tmp) {
    if (b->has_movbe) {
        x64_rex(b, 0, src, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF1);
        x64_modrm_sib(b, src, base, idx, scale, disp);
    } else {
        x64_mov_rr32(b, tmp, src);
        x64_bswap32(b, tmp);
        x64_mov_sib_mr32(b, base, idx, scale, disp, tmp);
    }
}

static inline void x64_movbe_store64_sib(X64Buf *b, int base, int idx, int scale, int32_t disp, int src, int tmp) {
    if (b->has_movbe) {
        x64_rex(b, 1, src, idx, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF1);
        x64_modrm_sib(b, src, base, idx, scale, disp);
    } else {
        x64_mov_rr64(b, tmp, src);
        x64_bswap64(b, tmp);
        x64_mov_sib_mr64(b, base, idx, scale, disp, tmp);
    }
}

static inline void x64_movbe_load16_m(X64Buf *b, int dst, int base, int32_t disp) {
    if (b->has_movbe) {
        x64_emit8(b, 0x66);
        x64_rex(b, 0, dst, 0, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_mem(b, dst, base, disp);
    } else {
        x64_movzx_r32_m16(b, dst, base, disp);
        x64_rol_ri16(b, dst, 8);
    }
}

static inline void x64_movbe_load64_m(X64Buf *b, int dst, int base, int32_t disp) {
    if (b->has_movbe) {
        x64_rex(b, 1, dst, 0, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF0);
        x64_modrm_mem(b, dst, base, disp);
    } else {
        x64_mov_rm64(b, dst, base, disp);
        x64_bswap64(b, dst);
    }
}

static inline void x64_movbe_store16_m(X64Buf *b, int base, int32_t disp, int src, int tmp) {
    if (b->has_movbe) {
        x64_emit8(b, 0x66);
        x64_rex(b, 0, src, 0, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF1);
        x64_modrm_mem(b, src, base, disp);
    } else {
        x64_movzx_r32_r16(b, tmp, src);
        x64_rol_ri16(b, tmp, 8);
        x64_mov_mr16(b, base, disp, tmp);
    }
}

static inline void x64_movbe_store32_m(X64Buf *b, int base, int32_t disp, int src, int tmp) {
    if (b->has_movbe) {
        x64_rex(b, 0, src, 0, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF1);
        x64_modrm_mem(b, src, base, disp);
    } else {
        x64_mov_rr32(b, tmp, src);
        x64_bswap32(b, tmp);
        x64_mov_mr32(b, base, disp, tmp);
    }
}

static inline void x64_movbe_store64_m(X64Buf *b, int base, int32_t disp, int src, int tmp) {
    if (b->has_movbe) {
        x64_rex(b, 1, src, 0, base);
        x64_emit8(b, 0x0F);
        x64_emit8(b, 0x38);
        x64_emit8(b, 0xF1);
        x64_modrm_mem(b, src, base, disp);
    } else {
        x64_mov_rr64(b, tmp, src);
        x64_bswap64(b, tmp);
        x64_mov_mr64(b, base, disp, tmp);
    }
}

/* --- Scalar SSE2 FP --- */
static inline void x64_sse_xx(X64Buf *b, uint8_t pre, uint8_t op, int dst, int src) {
    if (pre)
        x64_emit8(b, pre);
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, op);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_sse_xm(X64Buf *b, uint8_t pre, uint8_t op, int dst, int base, int32_t disp) {
    if (pre)
        x64_emit8(b, pre);
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, op);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_sse_mx(X64Buf *b, uint8_t pre, uint8_t op, int base, int32_t disp, int src) {
    if (pre)
        x64_emit8(b, pre);
    x64_rex(b, 0, src, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, op);
    x64_modrm_mem(b, src, base, disp);
}

static inline void x64_movsd_xx(X64Buf *b, int d, int s) {
    if (d != s)
        x64_sse_xx(b, 0xF2, 0x10, d, s);
}
static inline void x64_movsd_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0xF2, 0x10, d, p, o); }
static inline void x64_movsd_mx(X64Buf *b, int p, int32_t o, int s) { x64_sse_mx(b, 0xF2, 0x11, p, o, s); }
static inline void x64_movss_xx(X64Buf *b, int d, int s) {
    if (d != s)
        x64_sse_xx(b, 0xF3, 0x10, d, s);
}
static inline void x64_movss_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0xF3, 0x10, d, p, o); }
static inline void x64_movss_mx(X64Buf *b, int p, int32_t o, int s) { x64_sse_mx(b, 0xF3, 0x11, p, o, s); }

static inline void x64_addsd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF2, 0x58, d, s); }
static inline void x64_subsd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF2, 0x5C, d, s); }
static inline void x64_mulsd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF2, 0x59, d, s); }
static inline void x64_divsd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF2, 0x5E, d, s); }
static inline void x64_sqrtsd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF2, 0x51, d, s); }

static inline void x64_addss_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF3, 0x58, d, s); }
static inline void x64_subss_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF3, 0x5C, d, s); }
static inline void x64_mulss_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF3, 0x59, d, s); }
static inline void x64_divss_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF3, 0x5E, d, s); }

static inline void x64_ucomisd_xx(X64Buf *b, int a, int c) { x64_sse_xx(b, 0x66, 0x2E, a, c); }
static inline void x64_cvtsd2ss_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF2, 0x5A, d, s); }
static inline void x64_cvtss2sd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF3, 0x5A, d, s); }

static inline void x64_cvttsd2si32(X64Buf *b, int r32, int xmm) { x64_sse_xx(b, 0xF2, 0x2C, r32, xmm); }
static inline void x64_cvtsd2si32(X64Buf *b, int r32, int xmm) { x64_sse_xx(b, 0xF2, 0x2D, r32, xmm); }
static inline void x64_cvtsi2sd32(X64Buf *b, int xmm, int r32) { x64_sse_xx(b, 0xF2, 0x2A, xmm, r32); }
static inline void x64_ldmxcsr_sib(X64Buf *b, int base, int idx, int scale, int32_t disp) {
    x64_rex(b, 0, 0, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAE);
    x64_modrm_sib(b, 2, base, idx, scale, disp);
}

static inline void x64_andpd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x54, d, s); }
static inline void x64_orpd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x56, d, s); }
static inline void x64_xorpd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x57, d, s); }
static inline void x64_andpd_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0x54, d, p, o); }
static inline void x64_orpd_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0x56, d, p, o); }
static inline void x64_xorpd_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0x57, d, p, o); }

static inline void x64_movq_xr(X64Buf *b, int xmm, int gpr64) {
    x64_emit8(b, 0x66);
    x64_rex(b, 1, xmm, 0, gpr64);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x6E);
    x64_modrm_rr(b, xmm, gpr64);
}

static inline void x64_movq_rx(X64Buf *b, int gpr64, int xmm) {
    x64_emit8(b, 0x66);
    x64_rex(b, 1, xmm, 0, gpr64);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x7E);
    x64_modrm_rr(b, xmm, gpr64);
}

static inline void x64_movd_xr(X64Buf *b, int xmm, int gpr32) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, xmm, 0, gpr32);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x6E);
    x64_modrm_rr(b, xmm, gpr32);
}

static inline void x64_movd_rx(X64Buf *b, int gpr32, int xmm) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, xmm, 0, gpr32);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x7E);
    x64_modrm_rr(b, xmm, gpr32);
}

static inline void x64_ldmxcsr_m(X64Buf *b, int base, int32_t disp) {
    x64_rex(b, 0, 0, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAE);
    x64_modrm_mem(b, 2, base, disp);
}

static inline void x64_stmxcsr_m(X64Buf *b, int base, int32_t disp) {
    x64_rex(b, 0, 0, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0xAE);
    x64_modrm_mem(b, 3, base, disp);
}

/* --- 128-bit SSE2 / SSSE3 / SSE4.1 SIMD for AltiVec --- */
static inline void x64_sse38_xx(X64Buf *b, uint8_t op3, int dst, int src) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, dst, 0, src);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x38);
    x64_emit8(b, op3);
    x64_modrm_rr(b, dst, src);
}

static inline void x64_sse38_xm(X64Buf *b, uint8_t op3, int dst, int base, int32_t disp) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, dst, 0, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x38);
    x64_emit8(b, op3);
    x64_modrm_mem(b, dst, base, disp);
}

static inline void x64_movdqa_xx(X64Buf *b, int dst, int src) {
    if (dst != src)
        x64_sse_xx(b, 0x66, 0x6F, dst, src);
}
static inline void x64_movdqa_xm(X64Buf *b, int dst, int base, int32_t disp) { x64_sse_xm(b, 0x66, 0x6F, dst, base, disp); }
static inline void x64_movdqa_mx(X64Buf *b, int base, int32_t disp, int src) { x64_sse_mx(b, 0x66, 0x7F, base, disp, src); }
static inline void x64_movdqu_xm(X64Buf *b, int dst, int base, int32_t disp) { x64_sse_xm(b, 0xF3, 0x6F, dst, base, disp); }
static inline void x64_movdqu_mx(X64Buf *b, int base, int32_t disp, int src) { x64_sse_mx(b, 0xF3, 0x7F, base, disp, src); }

static inline void x64_movdqu_xm_sib(X64Buf *b, int dst, int base, int idx, int scale, int32_t disp) {
    x64_emit8(b, 0xF3);
    x64_rex(b, 0, dst, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x6F);
    x64_modrm_sib(b, dst, base, idx, scale, disp);
}

static inline void x64_movdqu_mx_sib(X64Buf *b, int base, int idx, int scale, int32_t disp, int src) {
    x64_emit8(b, 0xF3);
    x64_rex(b, 0, src, idx, base);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x7F);
    x64_modrm_sib(b, src, base, idx, scale, disp);
}

static inline void x64_pand_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xDB, d, s); }
static inline void x64_pand_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0xDB, d, p, o); }
static inline void x64_pandn_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xDF, d, s); }
static inline void x64_por_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xEB, d, s); }
static inline void x64_pxor_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xEF, d, s); }
static inline void x64_pxor_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0xEF, d, p, o); }

static inline void x64_pshufb_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x00, d, s); }
static inline void x64_pshufb_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse38_xm(b, 0x00, d, p, o); }
static inline void x64_pblendvb_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x10, d, s); } /* mask in XMM0 */
static inline void x64_palignr_xx(X64Buf *b, int d, int s, uint8_t imm) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, d, 0, s);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x3A);
    x64_emit8(b, 0x0F);
    x64_modrm_rr(b, d, s);
    x64_emit8(b, imm);
}
static inline void x64_pshufd_xx(X64Buf *b, int d, int s, uint8_t imm) {
    x64_sse_xx(b, 0x66, 0x70, d, s);
    x64_emit8(b, imm);
}
static inline void x64_punpcklbw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x60, d, s); }
static inline void x64_punpcklwd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x61, d, s); }
static inline void x64_punpckldq_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x62, d, s); }
static inline void x64_punpcklqdq_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x6C, d, s); }
static inline void x64_punpckhbw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x68, d, s); }
static inline void x64_punpckhwd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x69, d, s); }
static inline void x64_punpckhdq_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x6A, d, s); }
static inline void x64_punpckhqdq_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x6D, d, s); }

static inline void x64_pmullw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xD5, d, s); }
static inline void x64_pmulhw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE5, d, s); }
static inline void x64_pmulhuw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE4, d, s); }
static inline void x64_pmaddwd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xF5, d, s); }
static inline void x64_phaddd_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x02, d, s); }
static inline void x64_pmulld_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x40, d, s); }
static inline void x64_packsswb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x63, d, s); }
static inline void x64_packuswb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x67, d, s); }
static inline void x64_packssdw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x6B, d, s); }
static inline void x64_packusdw_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x2B, d, s); }

static inline void x64_paddb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xFC, d, s); }
static inline void x64_paddb_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0xFC, d, p, o); }
static inline void x64_paddw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xFD, d, s); }
static inline void x64_paddd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xFE, d, s); }
static inline void x64_psubb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xF8, d, s); }
static inline void x64_psubw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xF9, d, s); }
static inline void x64_psubd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xFA, d, s); }
static inline void x64_paddsb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xEC, d, s); }
static inline void x64_paddsw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xED, d, s); }
static inline void x64_paddusb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xDC, d, s); }
static inline void x64_paddusw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xDD, d, s); }
static inline void x64_psubsb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE8, d, s); }
static inline void x64_psubsw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE9, d, s); }
static inline void x64_psubusb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xD8, d, s); }
static inline void x64_psubusw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xD9, d, s); }

static inline void x64_pavgb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE0, d, s); }
static inline void x64_pavgw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE3, d, s); }
static inline void x64_pminub_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xDA, d, s); }
static inline void x64_pmaxub_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xDE, d, s); }
static inline void x64_pminsw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xEA, d, s); }
static inline void x64_pmaxsw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xEE, d, s); }
static inline void x64_pminsb_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x38, d, s); }
static inline void x64_pminsd_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x39, d, s); }
static inline void x64_pminuw_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x3A, d, s); }
static inline void x64_pminud_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x3B, d, s); }
static inline void x64_pmaxsb_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x3C, d, s); }
static inline void x64_pmaxsd_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x3D, d, s); }
static inline void x64_pmaxuw_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x3E, d, s); }
static inline void x64_pmaxud_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x3F, d, s); }

static inline void x64_pcmpeqb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x74, d, s); }
static inline void x64_pcmpeqw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x75, d, s); }
static inline void x64_pcmpeqd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x76, d, s); }
static inline void x64_pcmpeqd_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0x76, d, p, o); }
static inline void x64_pcmpeqq_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse38_xm(b, 0x29, d, p, o); }
static inline void x64_pcmpgtb_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x64, d, s); }
static inline void x64_pcmpgtb_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0x64, d, p, o); }
static inline void x64_pcmpgtw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x65, d, s); }
static inline void x64_pcmpgtd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x66, d, s); }
static inline void x64_pcmpgtd_xm(X64Buf *b, int d, int p, int32_t o) { x64_sse_xm(b, 0x66, 0x66, d, p, o); }
static inline void x64_ptest_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x17, d, s); }
static inline void x64_pmovmskb_rx(X64Buf *b, int r32, int xmm) { x64_sse_xx(b, 0x66, 0xD7, r32, xmm); }

static inline void x64_sse_shift_imm(X64Buf *b, uint8_t op, int digit, int xmm, uint8_t imm) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, 0, 0, xmm);
    x64_emit8(b, 0x0F);
    x64_emit8(b, op);
    x64_modrm_rr(b, digit, xmm);
    x64_emit8(b, imm);
}
static inline void x64_psllw_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x71, 6, d, i); }
static inline void x64_psrlw_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x71, 2, d, i); }
static inline void x64_psraw_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x71, 4, d, i); }
static inline void x64_pslld_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x72, 6, d, i); }
static inline void x64_psrld_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x72, 2, d, i); }
static inline void x64_psrad_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x72, 4, d, i); }
static inline void x64_pslldq_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x73, 7, d, i); }
static inline void x64_psrldq_imm(X64Buf *b, int d, uint8_t i) { x64_sse_shift_imm(b, 0x73, 3, d, i); }

static inline void x64_psllw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xF1, d, s); }
static inline void x64_psrlw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xD1, d, s); }
static inline void x64_psraw_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE1, d, s); }
static inline void x64_pslld_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xF2, d, s); }
static inline void x64_psrld_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xD2, d, s); }
static inline void x64_psrad_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0xE2, d, s); }

static inline void x64_pmovsxbw_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x20, d, s); }
static inline void x64_pmovsxwd_xx(X64Buf *b, int d, int s) { x64_sse38_xx(b, 0x23, d, s); }

static inline void x64_addps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x58, d, s); }
static inline void x64_subps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x5C, d, s); }
static inline void x64_mulps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x59, d, s); }
static inline void x64_divps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x5E, d, s); }
static inline void x64_sqrtps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x51, d, s); }
static inline void x64_minps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x5D, d, s); }
static inline void x64_maxps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x5F, d, s); }
static inline void x64_cvtdq2ps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x5B, d, s); }
static inline void x64_cvttps2dq_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0xF3, 0x5B, d, s); }
static inline void x64_roundps_xx(X64Buf *b, int d, int s, uint8_t imm8) {
    x64_emit8(b, 0x66);
    x64_rex(b, 0, d, 0, s);
    x64_emit8(b, 0x0F);
    x64_emit8(b, 0x3A);
    x64_emit8(b, 0x08);
    x64_modrm_rr(b, d, s);
    x64_emit8(b, imm8);
}
static inline void x64_cmpps_xx(X64Buf *b, int d, int s, uint8_t imm) {
    x64_sse_xx(b, 0, 0xC2, d, s);
    x64_emit8(b, imm);
}
static inline void x64_movmskps_rx(X64Buf *b, int r32, int xmm) { x64_sse_xx(b, 0, 0x50, r32, xmm); }
static inline void x64_cvtps2pd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x5A, d, s); }
static inline void x64_cvtpd2ps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x5A, d, s); }
static inline void x64_addpd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x58, d, s); }
static inline void x64_subpd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x5C, d, s); }
static inline void x64_mulpd_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0x66, 0x59, d, s); }
static inline void x64_movhlps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x12, d, s); }
static inline void x64_movlhps_xx(X64Buf *b, int d, int s) { x64_sse_xx(b, 0, 0x16, d, s); }
static inline void x64_shufps_xx(X64Buf *b, int d, int s, uint8_t imm) {
    x64_sse_xx(b, 0, 0xC6, d, s);
    x64_emit8(b, imm);
}

static inline void x64_vex3(X64Buf *b, uint8_t map, uint8_t pp, int w, uint8_t op, int dst, int src1, int rm) {
    x64_emit8(b, 0xC4);
    x64_emit8(b, (uint8_t)((((~(dst >> 3)) & 1) << 7) | (1 << 6) | (((~(rm >> 3)) & 1) << 5) | map));
    x64_emit8(b, (uint8_t)(((w & 1) << 7) | (((~src1) & 0xF) << 3) | pp));
    x64_emit8(b, op);
    x64_modrm_rr(b, dst, rm);
}

static inline void x64_vzeroupper(X64Buf *b) {
    x64_emit8(b, 0xC5);
    x64_emit8(b, 0xF8);
    x64_emit8(b, 0x77);
}

static inline void x64_vmovsd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x03, 0, 0x10, dst, src1, rm);
}
static inline void x64_vaddsd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x03, 0, 0x58, dst, src1, rm);
}
static inline void x64_vsubsd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x03, 0, 0x5C, dst, src1, rm);
}
static inline void x64_vmulsd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x03, 0, 0x59, dst, src1, rm);
}
static inline void x64_vdivsd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x03, 0, 0x5E, dst, src1, rm);
}

static inline void x64_vmovdqa_xx(X64Buf *b, int dst, int rm) {
    x64_vex3(b, 0x01, 0x01, 0, 0x6F, dst, 0, rm);
}
static inline void x64_vpaddd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x01, 0, 0xFE, dst, src1, rm);
}
static inline void x64_vpsubd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x01, 0, 0xFA, dst, src1, rm);
}
static inline void x64_vpor_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x01, 0, 0xEB, dst, src1, rm);
}
static inline void x64_vpxor_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x01, 0, 0xEF, dst, src1, rm);
}
static inline void x64_vpand_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex3(b, 0x01, 0x01, 0, 0xDB, dst, src1, rm);
}

/* 3-byte VEX-128 FMA3 (`dst = dst * src1 +- rm`): VEX.128.66.0F38 */
static inline void x64_vex_fma3(X64Buf *b, int w, uint8_t op, int dst, int src1, int rm) {
    x64_vex3(b, 0x02, 0x01, w, op, dst, src1, rm);
}

static inline void x64_vfmadd213sd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex_fma3(b, 1, 0xA9, dst, src1, rm);
}
static inline void x64_vfmsub213sd_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex_fma3(b, 1, 0xAB, dst, src1, rm);
}
static inline void x64_vfmadd213ss_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex_fma3(b, 0, 0xA9, dst, src1, rm);
}
static inline void x64_vfmsub213ss_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex_fma3(b, 0, 0xAB, dst, src1, rm);
}
static inline void x64_vfmadd213ps_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex_fma3(b, 0, 0xA8, dst, src1, rm);
}
static inline void x64_vfmsub213ps_xxx(X64Buf *b, int dst, int src1, int rm) {
    x64_vex_fma3(b, 0, 0xAA, dst, src1, rm);
}
