/* SPDX-License-Identifier: GPL-2.0-or-later */
/* AltiVec (VMX) -> x86_64 128-bit SSE2/SSSE3/SSE4.1 dynamic translator + XMM register cache.
 *
 * Included by epicycle/jit_x86_64.c after X64Ctx, add_stub, rc_*, and X64Buf helpers.
 * Canonical big-endian bytes in c->vr[32][16] are preserved in XMM6..XMM15.
 * XMM0..XMM5 are caller-scratch temporaries (XMM0 also acts as pblendvb implicit mask).
 */
#ifndef PT_VMX_X86_64_H
#define PT_VMX_X86_64_H

#define VMX_CONST_OFF(f) ((int32_t)(32u + offsetof(X64VmxConsts, f)))
#define VR_OFF(r) ((int32_t)(CPU_OFF(vr) + 16 * (r)))

static const int kVrPool[X64_VR_CACHE_SLOTS] = {
    X64_XMM6,  X64_XMM7,  X64_XMM8,  X64_XMM9,  X64_XMM10,
    X64_XMM11, X64_XMM12, X64_XMM13, X64_XMM14, X64_XMM15
};

static inline void xmm_store_slot(X64Buf *b, int is_fpr, int guest, int xmm) {
    if (is_fpr)
        x64_movsd_mx(b, X64_RBP, CPU_OFF(fpr) + 8 * guest, xmm);
    else
        x64_movdqa_mx(b, X64_RBP, VR_OFF(guest), xmm);
}

static inline void xmm_load_slot(X64Buf *b, int is_fpr, int xmm, int guest) {
    if (is_fpr)
        x64_movsd_xm(b, xmm, X64_RBP, CPU_OFF(fpr) + 8 * guest);
    else
        x64_movdqa_xm(b, xmm, X64_RBP, VR_OFF(guest));
}

static inline void xmm_switch_mode(X64Ctx *ctx, uint8_t to_fpr) {
    if (ctx->xmm_is_fpr == to_fpr)
        return;
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
        if (ctx->vr_slot_guest[s] >= 0) {
            if (ctx->vr_slot_dirty[s])
                xmm_store_slot(&ctx->b, ctx->xmm_is_fpr, ctx->vr_slot_guest[s], kVrPool[s]);
            ctx->vr_slot_guest[s] = -1;
            ctx->vr_slot_dirty[s] = 0;
        }
    }
    ctx->xmm_is_fpr = to_fpr;
}

static inline int vr_find(const X64Ctx *ctx, int v) {
    for (int i = 0; i < X64_VR_CACHE_SLOTS; i++)
        if (ctx->vr_slot_guest[i] == v)
            return i;
    return -1;
}

static inline int vr_alloc_slot(X64Ctx *ctx) {
    for (int i = 0; i < X64_VR_CACHE_SLOTS; i++)
        if (ctx->vr_slot_guest[i] < 0)
            return i;
    int best = 0;
    for (int i = 1; i < X64_VR_CACHE_SLOTS; i++)
        if (ctx->vr_slot_age[i] < ctx->vr_slot_age[best])
            best = i;
    if (ctx->vr_slot_dirty[best])
        xmm_store_slot(&ctx->b, ctx->xmm_is_fpr, ctx->vr_slot_guest[best], kVrPool[best]);
    ctx->vr_slot_guest[best] = -1;
    ctx->vr_slot_dirty[best] = 0;
    return best;
}

static inline int vr_read(X64Ctx *ctx, int v) {
    xmm_switch_mode(ctx, 0);
    int s = vr_find(ctx, v);
    if (s >= 0) {
        ctx->vr_slot_age[s] = ++ctx->vr_tick;
        return kVrPool[s];
    }
    s = vr_alloc_slot(ctx);
    x64_movdqa_xm(&ctx->b, kVrPool[s], X64_RBP, VR_OFF(v));
    ctx->vr_slot_guest[s] = (int8_t)v;
    ctx->vr_slot_dirty[s] = 0;
    ctx->vr_slot_age[s] = ++ctx->vr_tick;
    return kVrPool[s];
}

static inline int vr_write_nodirty(X64Ctx *ctx, int v, int *out_slot) {
    xmm_switch_mode(ctx, 0);
    int s = vr_find(ctx, v);
    if (s < 0)
        s = vr_alloc_slot(ctx);
    else if (ctx->vr_slot_dirty[s])
        x64_movdqa_mx(&ctx->b, X64_RBP, VR_OFF(v), kVrPool[s]);
    ctx->vr_slot_guest[s] = (int8_t)v;
    ctx->vr_slot_dirty[s] = 0;
    ctx->vr_slot_age[s] = ++ctx->vr_tick;
    if (out_slot)
        *out_slot = s;
    return kVrPool[s];
}

static inline int vr_write(X64Ctx *ctx, int v) {
    xmm_switch_mode(ctx, 0);
    int s = vr_find(ctx, v);
    if (s < 0)
        s = vr_alloc_slot(ctx);
    ctx->vr_slot_guest[s] = (int8_t)v;
    ctx->vr_slot_dirty[s] = 1;
    ctx->vr_slot_age[s] = ++ctx->vr_tick;
    return kVrPool[s];
}

static inline void vr_evict(X64Ctx *ctx, int v) {
    xmm_switch_mode(ctx, 0);
    int s = vr_find(ctx, v);
    if (s < 0)
        return;
    if (ctx->vr_slot_dirty[s])
        x64_movdqa_mx(&ctx->b, X64_RBP, VR_OFF(v), kVrPool[s]);
    ctx->vr_slot_guest[s] = -1;
    ctx->vr_slot_dirty[s] = 0;
}

static inline int fpr_read(X64Ctx *ctx, int f) {
    xmm_switch_mode(ctx, 1);
    int s = vr_find(ctx, f);
    if (s >= 0) {
        ctx->vr_slot_age[s] = ++ctx->vr_tick;
        return kVrPool[s];
    }
    s = vr_alloc_slot(ctx);
    x64_movsd_xm(&ctx->b, kVrPool[s], X64_RBP, CPU_OFF(fpr) + 8 * f);
    ctx->vr_slot_guest[s] = (int8_t)f;
    ctx->vr_slot_dirty[s] = 0;
    ctx->vr_slot_age[s] = ++ctx->vr_tick;
    return kVrPool[s];
}

static inline int fpr_write_nodirty(X64Ctx *ctx, int f, int *out_slot) {
    xmm_switch_mode(ctx, 1);
    int s = vr_find(ctx, f);
    if (s < 0)
        s = vr_alloc_slot(ctx);
    else if (ctx->vr_slot_dirty[s])
        x64_movsd_mx(&ctx->b, X64_RBP, CPU_OFF(fpr) + 8 * f, kVrPool[s]);
    ctx->vr_slot_guest[s] = (int8_t)f;
    ctx->vr_slot_dirty[s] = 0;
    ctx->vr_slot_age[s] = ++ctx->vr_tick;
    if (out_slot)
        *out_slot = s;
    return kVrPool[s];
}

static inline int fpr_write(X64Ctx *ctx, int f) {
    xmm_switch_mode(ctx, 1);
    int s = vr_find(ctx, f);
    if (s < 0)
        s = vr_alloc_slot(ctx);
    ctx->vr_slot_guest[s] = (int8_t)f;
    ctx->vr_slot_dirty[s] = 1;
    ctx->vr_slot_age[s] = ++ctx->vr_tick;
    return kVrPool[s];
}

static inline void vr_flush_all(X64Ctx *ctx) {
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
        if (ctx->vr_slot_guest[s] >= 0 && ctx->vr_slot_dirty[s]) {
            xmm_store_slot(&ctx->b, ctx->xmm_is_fpr, ctx->vr_slot_guest[s], kVrPool[s]);
            ctx->vr_slot_dirty[s] = 0;
        }
    }
}

static inline void vr_snapshot_take(const X64Ctx *ctx, int8_t guest[X64_VR_CACHE_SLOTS],
                                    uint8_t dirty[X64_VR_CACHE_SLOTS]) {
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
        guest[s] = ctx->vr_slot_guest[s];
        dirty[s] = ctx->vr_slot_dirty[s];
    }
}

static inline void emit_vr_flush_snapshot(X64Buf *b, const int8_t guest[X64_VR_CACHE_SLOTS],
                                          const uint8_t dirty[X64_VR_CACHE_SLOTS], int is_fpr) {
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++)
        if (guest[s] >= 0 && dirty[s])
            xmm_store_slot(b, is_fpr, guest[s], kVrPool[s]);
}

static inline void emit_vr_reload_snapshot(X64Buf *b, const int8_t guest[X64_VR_CACHE_SLOTS], int is_fpr) {
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++)
        if (guest[s] >= 0)
            xmm_load_slot(b, is_fpr, kVrPool[s], guest[s]);
}

/* Emit CR6 update from XMM byte comparison mask in `mask_xmm` (each lane all 0xFF or all 0x00).
 * Clobbers RAX, RDX, RCX, RSI. */
static inline void vmx_emit_cr6_all_none(X64Ctx *ctx, int mask_xmm) {
    X64Buf *b = &ctx->b;
    x64_pmovmskb_rx(b, X64_RAX, mask_xmm);
    /* cr_make(all, 0, none, 0):
     *   none (eax == 0)     -> lt=0, eq=1 -> 0x8000000000000000
     *   all  (eax == 0xFFFF)-> lt=1, eq=0 -> 0xE000000000000001
     *   mixed               -> lt=0, eq=0 -> 0xA000000000000001
     */
    x64_mov_ri64(b, X64_RDX, cr_make(0, 0, 0, 0));
    x64_mov_ri64(b, X64_RCX, cr_make(1, 0, 0, 0));
    x64_mov_ri64(b, X64_RSI, cr_make(0, 0, 1, 0));
    x64_cmp_ri32(b, X64_RAX, 0xFFFF);
    x64_cmovcc_rr64(b, X64_CC_E, X64_RDX, X64_RCX);
    x64_test_rr32(b, X64_RAX, X64_RAX);
    x64_cmovcc_rr64(b, X64_CC_Z, X64_RDX, X64_RSI);
    x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8 * 6, X64_RDX);
}

/* Swap 16-bit (`n==2`) or 32-bit (`n==4`) lanes between big-endian VR memory order and host LE XMM order. */
static inline void vmx_swap_lanes(X64Buf *b, int xmm, int n) {
    if (n == 2)
        x64_pshufb_xm(b, xmm, X64_R12, VMX_CONST_OFF(rev16));
    else if (n == 4)
        x64_pshufb_xm(b, xmm, X64_R12, VMX_CONST_OFF(rev32));
}

/* Broadcast low 8/16/32 bits of EAX into `dst_xmm`. Uses RAX/XMM. */
static inline void vmx_splat_eax(X64Buf *b, int dst_xmm, uint32_t imm32) {
    x64_mov_ri32(b, X64_RAX, imm32);
    x64_movd_xr(b, dst_xmm, X64_RAX);
    x64_pshufd_xx(b, dst_xmm, dst_xmm, 0);
}

static inline void emit_vmx_accum_bad_f32(X64Buf *b, int reg, int bad_acc, int t0, int t1) {
    x64_movdqa_xx(b, t0, reg);
    x64_pand_xm(b, t0, X64_R12, VMX_CONST_OFF(abs32_le));
    x64_movdqa_xx(b, t1, t0);
    x64_pcmpgtd_xm(b, t1, X64_R12, VMX_CONST_OFF(max_fin32_le));
    x64_por_xx(b, bad_acc, t1);
    x64_movdqa_xm(b, t1, X64_R12, VMX_CONST_OFF(min_norm32_le));
    x64_pcmpgtd_xx(b, t1, t0);
    x64_pand_xx(b, t1, t0);
    x64_por_xx(b, bad_acc, t1);
}

/* reg = mask ? src : reg (bitwise). Clobbers `mask`. */
static inline void vmx_blend_mask(X64Buf *b, int reg, int src, int mask) {
    x64_pand_xx(b, src, mask);
    x64_pandn_xx(b, mask, reg);
    x64_por_xx(b, mask, src);
    x64_movdqa_xx(b, reg, mask);
}

/* NJ flush of native f32 lanes: denormals (exponent 0) become signed zero, as altivec.c vf_bits. */
static inline void vmx_flush_denorm_f32(X64Buf *b, int reg, int t0, int t1) {
    x64_movdqa_xx(b, t0, reg);
    x64_pand_xm(b, t0, X64_R12, VMX_CONST_OFF(exp32_le));
    x64_pxor_xx(b, t1, t1);
    x64_pcmpeqd_xx(b, t0, t1);
    x64_pand_xm(b, t0, X64_R12, VMX_CONST_OFF(abs32_le));
    x64_pandn_xx(b, t0, reg);
    x64_movdqa_xx(b, reg, t0);
}

/* Per-lane variable shift/rotate (vrl/vsl/vsr/vsra b/h/w) by binary stages. XMM0 = values (native lanes for 16/32),
 * XMM1 = counts already masked to the lane width. Result in XMM0. Clobbers XMM2..XMM5 and RAX. */
static inline void vmx_emit_var_shift(X64Buf *b, unsigned family, unsigned lane) {
    unsigned bits = 8u << lane;
    for (unsigned k = 1; k < bits; k <<= 1) {
        uint32_t ksplat = lane == 0 ? 0x01010101u * k : lane == 1 ? 0x00010001u * k : k;
        vmx_splat_eax(b, X64_XMM4, ksplat);
        x64_movdqa_xx(b, X64_XMM2, X64_XMM1);
        x64_pand_xx(b, X64_XMM2, X64_XMM4);
        if (lane == 0) x64_pcmpeqb_xx(b, X64_XMM2, X64_XMM4);
        else if (lane == 1) x64_pcmpeqw_xx(b, X64_XMM2, X64_XMM4);
        else x64_pcmpeqd_xx(b, X64_XMM2, X64_XMM4);
        x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
        if (lane == 0) {
            uint32_t lo_keep = ((0xFFu << k) & 0xFFu) * 0x01010101u, hi_keep = (0xFFu >> k) * 0x01010101u;
            if (family == 0x104u) {
                x64_psllw_imm(b, X64_XMM3, (uint8_t)k);
                vmx_splat_eax(b, X64_XMM4, lo_keep);
                x64_pand_xx(b, X64_XMM3, X64_XMM4);
            } else if (family == 0x204u) {
                x64_psrlw_imm(b, X64_XMM3, (uint8_t)k);
                vmx_splat_eax(b, X64_XMM4, hi_keep);
                x64_pand_xx(b, X64_XMM3, X64_XMM4);
            } else if (family == 0x304u) {
                x64_movdqa_xx(b, X64_XMM5, X64_XMM0);
                x64_psraw_imm(b, X64_XMM3, (uint8_t)k);
                x64_psllw_imm(b, X64_XMM5, 8);
                x64_psraw_imm(b, X64_XMM5, (uint8_t)k);
                x64_psrlw_imm(b, X64_XMM5, 8);
                x64_movdqa_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(mask8_lo));
                x64_pandn_xx(b, X64_XMM4, X64_XMM3);
                x64_por_xx(b, X64_XMM4, X64_XMM5);
                x64_movdqa_xx(b, X64_XMM3, X64_XMM4);
            } else {
                x64_movdqa_xx(b, X64_XMM5, X64_XMM0);
                x64_psllw_imm(b, X64_XMM3, (uint8_t)k);
                vmx_splat_eax(b, X64_XMM4, lo_keep);
                x64_pand_xx(b, X64_XMM3, X64_XMM4);
                x64_psrlw_imm(b, X64_XMM5, (uint8_t)(8u - k));
                vmx_splat_eax(b, X64_XMM4, (0xFFu >> (8u - k)) * 0x01010101u);
                x64_pand_xx(b, X64_XMM5, X64_XMM4);
                x64_por_xx(b, X64_XMM3, X64_XMM5);
            }
        } else if (lane == 1) {
            if (family == 0x104u) x64_psllw_imm(b, X64_XMM3, (uint8_t)k);
            else if (family == 0x204u) x64_psrlw_imm(b, X64_XMM3, (uint8_t)k);
            else if (family == 0x304u) x64_psraw_imm(b, X64_XMM3, (uint8_t)k);
            else {
                x64_movdqa_xx(b, X64_XMM5, X64_XMM0);
                x64_psllw_imm(b, X64_XMM3, (uint8_t)k);
                x64_psrlw_imm(b, X64_XMM5, (uint8_t)(16u - k));
                x64_por_xx(b, X64_XMM3, X64_XMM5);
            }
        } else {
            if (family == 0x104u) x64_pslld_imm(b, X64_XMM3, (uint8_t)k);
            else if (family == 0x204u) x64_psrld_imm(b, X64_XMM3, (uint8_t)k);
            else if (family == 0x304u) x64_psrad_imm(b, X64_XMM3, (uint8_t)k);
            else {
                x64_movdqa_xx(b, X64_XMM5, X64_XMM0);
                x64_pslld_imm(b, X64_XMM3, (uint8_t)k);
                x64_psrld_imm(b, X64_XMM5, (uint8_t)(32u - k));
                x64_por_xx(b, X64_XMM3, X64_XMM5);
            }
        }
        vmx_blend_mask(b, X64_XMM0, X64_XMM3, X64_XMM2);
    }
}

/* Opcode 31 VMX memory instructions: returns -1 if unsupported/should stop, 0 if handled, 1 if exception/end. */
static int vmx_translate_mem(X64Ctx *ctx, uint32_t in) {
    X64Buf *b = &ctx->b;
    int xo = (in >> 1) & 0x3FF, d = (in >> 21) & 31, a = (in >> 16) & 31, breg = (in >> 11) & 31;

    switch (xo) {
    case 6:
    case 38:
    case 7:
    case 39:
    case 71:
    case 103:
    case 359:
    case 135:
    case 167:
    case 199:
    case 231:
    case 487:
    case 342:
    case 374:
    case 822:
    case 758:
        break;
    default:
        return 1; /* Signal caller: not a VMX mem opcode */
    }

    if (!ctx->has_vec)
        return -1;

    if (xo == 342 || xo == 374 || xo == 822 || xo == 758) {
        ctx->insns++;
        return 0; /* dst/dstt/dstst/dststt/dss/dssall hints */
    }

    if (emit_require_vec(ctx) < 0)
        return -1;

    if (xo == 6 || xo == 38) { /* lvsl / lvsr */
        emit_ea_idx(ctx, a, breg);
        x64_and_ri32(b, X64_RDI, 15);
        x64_imul_rri32(b, X64_RAX, X64_RDI, 0x01010101);
        x64_movd_xr(b, X64_XMM0, X64_RAX);
        x64_pshufd_xx(b, X64_XMM0, X64_XMM0, 0);
        int xd = vr_write(ctx, d);
        if (xo == 6) {
            x64_movdqa_xx(b, xd, X64_XMM0);
            x64_paddb_xm(b, xd, X64_R12, VMX_CONST_OFF(lvsl_base));
        } else {
            x64_movdqa_xm(b, xd, X64_R12, VMX_CONST_OFF(lvsr_base));
            x64_psubb_xx(b, xd, X64_XMM0);
        }
        ctx->insns++;
        return 0;
    }

    if (xo == 103 || xo == 359) { /* lvx / lvxl */
        emit_ea_idx(ctx, a, breg);
        x64_and_ri32(b, X64_RDI, ~15);
        X64Stub *st = hvf_mode ? NULL : add_stub(ctx, STUB_VEC_SLOW_LD);
        if (!hvf_mode && !st)
            return -1;
        if (hvf_mode) {
            int slot = 0;
            int xd = vr_write_nodirty(ctx, d, &slot);
            const uint8_t *before = b->p;
            x64_movdqu_xm(b, xd, X64_RDI, 0);
            record_mem_site(ctx, before, b->p, 1, 16, 0, 1, 0, d, 0);
            ctx->vr_slot_dirty[slot] = 1;
        } else {
            st->dst_reg = d;
            x64_mov_rr32(b, X64_RDX, X64_RDI);
            x64_shr_ri32(b, X64_RDX, 12);
            x64_mov_rr64(b, X64_RSI, X64_RDX);
            x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
            x64_shl_ri32(b, X64_RDX, 4);
            x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(rd_gen));
            x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
            x64_emit8(b, 0x39);
            x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(rd));
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(rd) + 8);
            x64_movdqu_xm_sib(b, X64_XMM0, X64_R11, X64_RDI, 0, 0);
            st->resume = b->p;
            int xd = vr_write(ctx, d);
            x64_movdqa_xx(b, xd, X64_XMM0);
        }
        ctx->insns++;
        return 0;
    }

    if (xo == 231 || xo == 487) { /* stvx / stvxl */
        int xs = vr_read(ctx, d);
        emit_ea_idx(ctx, a, breg);
        x64_and_ri32(b, X64_RDI, ~15);
        if (hvf_mode) {
            const uint8_t *before = b->p;
            x64_movdqu_mx(b, X64_RDI, 0, xs);
            record_mem_site(ctx, before, b->p, 0, 16, 0, 1, 0, d, 0);
        } else {
            X64Stub *st = add_stub(ctx, STUB_VEC_SLOW_ST);
            if (!st)
                return -1;
            st->dst_reg = d;
            x64_movdqa_xx(b, X64_XMM0, xs);
            x64_mov_rr32(b, X64_RDX, X64_RDI);
            x64_shr_ri32(b, X64_RDX, 12);
            x64_mov_rr64(b, X64_RSI, X64_RDX);
            x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
            x64_shl_ri32(b, X64_RDX, 4);
            x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(wr_gen));
            x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
            x64_emit8(b, 0x39);
            x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(wr));
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(wr) + 8);
            x64_movdqu_mx_sib(b, X64_R11, X64_RDI, 0, 0, X64_XMM0);
            st->resume = b->p;
        }
        ctx->insns++;
        return 0;
    }

    /* Element loads/stores: lvebx(7)/lvehx(39)/lvewx(71)/stvebx(135)/stvehx(167)/stvewx(199). */
    int is_store = (xo >= 135);
    int bytes = (xo == 7 || xo == 135) ? 1 : (xo == 39 || xo == 167) ? 2 : 4;
    vr_evict(ctx, d);
    emit_ea_idx(ctx, a, breg);
    if (bytes > 1)
        x64_and_ri32(b, X64_RDI, ~(bytes - 1));
    X64Stub *st = NULL;
    if (!hvf_mode) {
        st = add_stub(ctx, is_store ? STUB_SLOW_ST : STUB_SLOW_LD);
        if (!st)
            return -1;
        st->bytes = bytes;
        st->byte_rev = 1;
        st->upd_reg = -1;
        if (!is_store)
            st->keep_rdi = 1;
    }

    if (is_store) {
        x64_mov_rr32(b, X64_RSI, X64_RDI);
        x64_and_ri32(b, X64_RSI, 15);
        if (bytes == 1) {
            x64_rex(b, 0, X64_RCX, X64_RSI, X64_RBP);
            x64_emit8(b, 0x0F);
            x64_emit8(b, 0xB6);
            x64_modrm_sib(b, X64_RCX, X64_RBP, X64_RSI, 0, VR_OFF(d));
        } else if (bytes == 2) {
            x64_rex(b, 0, X64_RCX, X64_RSI, X64_RBP);
            x64_emit8(b, 0x0F);
            x64_emit8(b, 0xB7);
            x64_modrm_sib(b, X64_RCX, X64_RBP, X64_RSI, 0, VR_OFF(d));
        } else {
            x64_mov_sib_rm32(b, X64_RCX, X64_RBP, X64_RSI, 0, VR_OFF(d));
        }
        if (hvf_mode) {
            const uint8_t *before = b->p;
            if (bytes == 1)
                x64_mov_mr8(b, X64_RDI, 0, X64_RCX);
            else if (bytes == 2)
                x64_mov_mr16(b, X64_RDI, 0, X64_RCX);
            else
                x64_mov_mr32(b, X64_RDI, 0, X64_RCX);
            record_mem_site(ctx, before, b->p, 0, bytes, 0, 1, 0, 0, 0);
        } else {
            x64_mov_rr32(b, X64_RDX, X64_RDI);
            x64_shr_ri32(b, X64_RDX, 12);
            x64_mov_rr64(b, X64_RSI, X64_RDX);
            x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
            x64_shl_ri32(b, X64_RDX, 4);
            x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(wr_gen));
            x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
            x64_emit8(b, 0x39);
            x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(wr));
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(wr) + 8);
            if (bytes == 1)
                x64_mov_sib_mr8(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
            else if (bytes == 2)
                x64_mov_sib_mr16(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
            else
                x64_mov_sib_mr32(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
            st->resume = b->p;
        }
    } else {
        if (hvf_mode) {
            const uint8_t *before = b->p;
            if (bytes == 1)
                x64_movzx_r32_m8(b, X64_RAX, X64_RDI, 0);
            else if (bytes == 2)
                x64_movzx_r32_m16(b, X64_RAX, X64_RDI, 0);
            else
                x64_mov_rm32(b, X64_RAX, X64_RDI, 0);
            record_mem_site(ctx, before, b->p, 1, bytes, 0, 1, 0, 0, 0);
        } else {
            x64_mov_rr32(b, X64_RDX, X64_RDI);
            x64_shr_ri32(b, X64_RDX, 12);
            x64_mov_rr64(b, X64_RSI, X64_RDX);
            x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
            x64_shl_ri32(b, X64_RDX, 4);
            x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(rd_gen));
            x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
            x64_emit8(b, 0x39);
            x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(rd));
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(rd) + 8);
            if (bytes == 1)
                x64_movzx_r32_sib8(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
            else if (bytes == 2)
                x64_movzx_r32_sib16(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
            else
                x64_mov_sib_rm32(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
            st->resume = b->p;
        }
        x64_and_ri32(b, X64_RDI, 15);
        if (bytes == 1)
            x64_mov_sib_mr8(b, X64_RBP, X64_RDI, 0, VR_OFF(d), X64_RAX);
        else if (bytes == 2)
            x64_mov_sib_mr16(b, X64_RBP, X64_RDI, 0, VR_OFF(d), X64_RAX);
        else
            x64_mov_sib_mr32(b, X64_RBP, X64_RDI, 0, VR_OFF(d), X64_RAX);
    }
    ctx->insns++;
    return 0;
}

/* Opcode 4 AltiVec ALU / Float / Permute instructions. Returns 0 = ok, -1 = fallback/stop block. */
static int vmx_translate_op4_body(X64Ctx *ctx, uint32_t in) {

    X64Buf *b = &ctx->b;
    unsigned d = (in >> 21) & 31, a = (in >> 16) & 31, breg = (in >> 11) & 31;
    unsigned creg = (in >> 6) & 31, xo = in & 2047u, low = xo & 63u;

    /* VSCR move instructions: mfvscr (0x604) and mtvscr (0x644) */
    if (xo == 0x604) {
        int xd = vr_write(ctx, (int)d);
        x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(vscr));
        x64_bswap32(b, X64_RAX);
        x64_movd_xr(b, xd, X64_RAX);
        x64_pslldq_imm(b, xd, 12);
        ctx->insns++;
        return 0;
    }
    if (xo == 0x644) {
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xb);
        x64_psrldq_imm(b, X64_XMM0, 12);
        x64_movd_rx(b, X64_RAX, X64_XMM0);
        x64_bswap32(b, X64_RAX);
        x64_and_ri32(b, X64_RAX, 0x00010001);
        x64_mov_mr32(b, X64_RBP, CPU_OFF(vscr), X64_RAX);
        ctx->insns++;
        return 0;
    }

    /* Logical bitwise ops */
    if (xo == 0x404 || xo == 0x444 || xo == 0x484 || xo == 0x4c4 || xo == 0x504) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        if (xo == 0x444) { /* vandc: a & ~b -> pandn(dst=~dst & src) */
            x64_movdqa_xx(b, X64_XMM0, xb);
            x64_pandn_xx(b, X64_XMM0, xa);
        } else if (b->has_fma3) {
            if (xo == 0x404)
                x64_vpand_xxx(b, X64_XMM0, xa, xb);
            else if (xo == 0x484)
                x64_vpor_xxx(b, X64_XMM0, xa, xb);
            else if (xo == 0x4c4)
                x64_vpxor_xxx(b, X64_XMM0, xa, xb);
            else {
                x64_vpor_xxx(b, X64_XMM0, xa, xb);
                x64_movdqa_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(allff));
                x64_vpxor_xxx(b, X64_XMM0, X64_XMM0, X64_XMM1);
            }
        } else {
            x64_movdqa_xx(b, X64_XMM0, xa);
            if (xo == 0x404)
                x64_pand_xx(b, X64_XMM0, xb);
            else if (xo == 0x484)
                x64_por_xx(b, X64_XMM0, xb);
            else if (xo == 0x4c4)
                x64_pxor_xx(b, X64_XMM0, xb);
            else {
                x64_por_xx(b, X64_XMM0, xb);
                x64_pxor_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(allff));
            }
        }
        int xd = vr_write(ctx, (int)d);
        if (b->has_fma3)
            x64_vmovdqa_xx(b, xd, X64_XMM0);
        else
            x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* VA-form bitwise/permute/shift-double */
    if (low == 42 || low == 43 || low == 44) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        if (low == 42) { /* vsel: (a & ~c) | (b & c) */
            int xc = vr_read(ctx, (int)creg);
            x64_movdqa_xx(b, X64_XMM0, xc);
            x64_pandn_xx(b, X64_XMM0, xa);
            x64_movdqa_xx(b, X64_XMM1, xc);
            x64_pand_xx(b, X64_XMM1, xb);
            x64_por_xx(b, X64_XMM0, X64_XMM1);
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
        if (low == 43 && b->has_ssse3 && b->has_sse41) { /* vperm */
            int xc = vr_read(ctx, (int)creg);
            x64_movdqa_xx(b, X64_XMM2, xc);
            x64_pand_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(mask31));
            x64_movdqa_xx(b, X64_XMM0, X64_XMM2);
            x64_psllw_imm(b, X64_XMM0, 3); /* bit 4 -> bit 7 within each byte */
            x64_movdqa_xx(b, X64_XMM1, xa);
            x64_pshufb_xx(b, X64_XMM1, X64_XMM2);
            x64_movdqa_xx(b, X64_XMM3, xb);
            x64_pshufb_xx(b, X64_XMM3, X64_XMM2);
            x64_pblendvb_xx(b, X64_XMM1, X64_XMM3); /* uses XMM0 bit 7 */
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM1);
            ctx->insns++;
            return 0;
        }
        if (low == 44 && b->has_ssse3) { /* vsldoi */
            uint8_t sh = (uint8_t)(creg & 15u);
            x64_movdqa_xx(b, X64_XMM0, xb);
            if (sh)
                x64_palignr_xx(b, X64_XMM0, xa, sh);
            else
                x64_movdqa_xx(b, X64_XMM0, xa);
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
    }

    unsigned lane = (xo >> 6) & 3u, n = 1u << lane, family = xo & ~0xC0u;

    /* Splats & Merges */
    if ((xo & 63u) == 12u && lane < 3u) {
        if (family == 0x20c && b->has_ssse3) { /* vspltb / h / w */
            int xb = vr_read(ctx, (int)breg);
            if (lane == 0) {
                uint32_t u = a & 15u;
                vmx_splat_eax(b, X64_XMM1, u * 0x01010101u);
                x64_movdqa_xx(b, X64_XMM0, xb);
                x64_pshufb_xx(b, X64_XMM0, X64_XMM1);
            } else if (lane == 1) {
                uint32_t idx = (a & 7u) * 2u;
                uint32_t pair = idx | ((idx + 1u) << 8);
                vmx_splat_eax(b, X64_XMM1, pair * 0x00010001u);
                x64_movdqa_xx(b, X64_XMM0, xb);
                x64_pshufb_xx(b, X64_XMM0, X64_XMM1);
            } else {
                uint32_t idx = a & 3u;
                x64_pshufd_xx(b, X64_XMM0, xb, (uint8_t)(idx * 0x55u));
            }
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
        if (family == 0x30c) { /* vspltisb / h / w */
            int32_t simm5 = (a < 16u) ? (int32_t)a : (int32_t)a - 32;
            uint32_t u = (lane == 0)   ? ((uint8_t)simm5 * 0x01010101u)
                         : (lane == 1) ? (__builtin_bswap16((uint16_t)simm5) * 0x00010001u)
                                       : __builtin_bswap32((uint32_t)simm5);
            int xd = vr_write(ctx, (int)d);
            vmx_splat_eax(b, xd, u);
            ctx->insns++;
            return 0;
        }
        if (family == 0x00c || family == 0x10c) { /* vmrgh* / vmrgl* */
            int xa = vr_read(ctx, (int)a);
            int xb = vr_read(ctx, (int)breg);
            x64_movdqa_xx(b, X64_XMM0, xa);
            if (family == 0x00c) {
                if (lane == 0)
                    x64_punpcklbw_xx(b, X64_XMM0, xb);
                else if (lane == 1)
                    x64_punpcklwd_xx(b, X64_XMM0, xb);
                else
                    x64_punpckldq_xx(b, X64_XMM0, xb);
            } else {
                if (lane == 0)
                    x64_punpckhbw_xx(b, X64_XMM0, xb);
                else if (lane == 1)
                    x64_punpckhwd_xx(b, X64_XMM0, xb);
                else
                    x64_punpckhdq_xx(b, X64_XMM0, xb);
            }
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
    }

    /* Vector byte shifts vslo (0x40c) / vsro (0x44c) */
    if ((xo == 0x40c || xo == 0x44c) && b->has_ssse3) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        /* Extract sh = (vb[15] >> 3) & 15; broadcast to XMM1. */
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_psrldq_imm(b, X64_XMM1, 15);
        x64_movd_rx(b, X64_RAX, X64_XMM1);
        x64_shr_ri32(b, X64_RAX, 3);
        x64_and_ri32(b, X64_RAX, 15);
        x64_imul_rri32(b, X64_RAX, X64_RAX, 0x01010101);
        x64_movd_xr(b, X64_XMM1, X64_RAX);
        x64_pshufd_xx(b, X64_XMM1, X64_XMM1, 0);
        x64_movdqa_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(lvsl_base));
        if (xo == 0x40c) {
            x64_paddb_xx(b, X64_XMM2, X64_XMM1);
            x64_movdqa_xx(b, X64_XMM3, X64_XMM2);
            x64_pcmpgtb_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(mask15));
        } else {
            x64_psubb_xx(b, X64_XMM2, X64_XMM1);
            x64_pxor_xx(b, X64_XMM3, X64_XMM3);
            x64_pcmpgtb_xx(b, X64_XMM3, X64_XMM2); /* 0 > idx => idx < 0 */
        }
        x64_por_xx(b, X64_XMM2, X64_XMM3); /* bit 7 set where out-of-range -> 0 byte */
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_pshufb_xx(b, X64_XMM0, X64_XMM2);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* Packs & Unpacks */
    if ((xo == 0x00e || xo == 0x04e) && b->has_ssse3) { /* vpkuhum / vpkuwum */
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int32_t lo_off = (xo == 0x00e) ? VMX_CONST_OFF(pack_b_lo) : VMX_CONST_OFF(pack_h_lo);
        int32_t hi_off = (xo == 0x00e) ? VMX_CONST_OFF(pack_b_hi) : VMX_CONST_OFF(pack_h_hi);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, lo_off);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_pshufb_xm(b, X64_XMM1, X64_R12, hi_off);
        x64_por_xx(b, X64_XMM0, X64_XMM1);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }
    if ((xo == 0x10e || xo == 0x08e || xo == 0x18e || xo == 0x1ce || xo == 0x14e || xo == 0x0ce) &&
        b->has_ssse3 && ((xo == 0x10e || xo == 0x18e || xo == 0x1ce) || b->has_sse41)) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int is_w = (xo == 0x1ce || xo == 0x14e || xo == 0x0ce);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        vmx_swap_lanes(b, X64_XMM0, is_w ? 4 : 2);
        vmx_swap_lanes(b, X64_XMM1, is_w ? 4 : 2);

        /* SAT check + optional unsigned clamp before signed SSE pack */
        x64_pxor_xx(b, X64_XMM4, X64_XMM4);
        if (xo == 0x10e || xo == 0x08e) {
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_por_xx(b, X64_XMM2, X64_XMM1);
            x64_psrlw_imm(b, X64_XMM2, 8);
            x64_pcmpeqw_xx(b, X64_XMM2, X64_XMM4);
            if (xo == 0x08e) {
                x64_pcmpeqw_xx(b, X64_XMM3, X64_XMM3);
                x64_psrlw_imm(b, X64_XMM3, 8); /* 8x 0x00FF */
                x64_pminuw_xx(b, X64_XMM0, X64_XMM3);
                x64_pminuw_xx(b, X64_XMM1, X64_XMM3);
            }
            x64_packuswb_xx(b, X64_XMM0, X64_XMM1);
        } else if (xo == 0x18e) {
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_psllw_imm(b, X64_XMM2, 8);
            x64_psraw_imm(b, X64_XMM2, 8);
            x64_pcmpeqw_xx(b, X64_XMM2, X64_XMM0);
            x64_movdqa_xx(b, X64_XMM3, X64_XMM1);
            x64_psllw_imm(b, X64_XMM3, 8);
            x64_psraw_imm(b, X64_XMM3, 8);
            x64_pcmpeqw_xx(b, X64_XMM3, X64_XMM1);
            x64_pand_xx(b, X64_XMM2, X64_XMM3);
            x64_packsswb_xx(b, X64_XMM0, X64_XMM1);
        } else if (xo == 0x1ce) {
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_pslld_imm(b, X64_XMM2, 16);
            x64_psrad_imm(b, X64_XMM2, 16);
            x64_pcmpeqd_xx(b, X64_XMM2, X64_XMM0);
            x64_movdqa_xx(b, X64_XMM3, X64_XMM1);
            x64_pslld_imm(b, X64_XMM3, 16);
            x64_psrad_imm(b, X64_XMM3, 16);
            x64_pcmpeqd_xx(b, X64_XMM3, X64_XMM1);
            x64_pand_xx(b, X64_XMM2, X64_XMM3);
            x64_packssdw_xx(b, X64_XMM0, X64_XMM1);
            vmx_swap_lanes(b, X64_XMM0, 2);
        } else { /* 0x14e vpkswus, 0x0ce vpkuwus */
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_por_xx(b, X64_XMM2, X64_XMM1);
            x64_psrld_imm(b, X64_XMM2, 16);
            x64_pcmpeqd_xx(b, X64_XMM2, X64_XMM4);
            if (xo == 0x0ce) {
                x64_pcmpeqd_xx(b, X64_XMM3, X64_XMM3);
                x64_psrld_imm(b, X64_XMM3, 16); /* 4x 0x0000FFFF */
                x64_pminud_xx(b, X64_XMM0, X64_XMM3);
                x64_pminud_xx(b, X64_XMM1, X64_XMM3);
            }
            x64_packusdw_xx(b, X64_XMM0, X64_XMM1);
            vmx_swap_lanes(b, X64_XMM0, 2);
        }
        x64_pmovmskb_rx(b, X64_RAX, X64_XMM2);
        x64_cmp_ri32(b, X64_RAX, 0xFFFF);
        size_t j_nosat = x64_jcc_rel32(b, X64_CC_E);
        x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
        x64_patch_rel32(b, j_nosat, b->p);

        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }
    if ((low == 32u || low == 33u || low == 34u) && b->has_ssse3) { /* vmhaddshs / vmhraddshs / vmladduhm */
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xc = vr_read(ctx, (int)creg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_movdqa_xx(b, X64_XMM2, xc);
        vmx_swap_lanes(b, X64_XMM0, 2);
        vmx_swap_lanes(b, X64_XMM1, 2);
        vmx_swap_lanes(b, X64_XMM2, 2);
        if (low == 34u) {
            x64_pmullw_xx(b, X64_XMM0, X64_XMM1);
            x64_paddw_xx(b, X64_XMM0, X64_XMM2);
            vmx_swap_lanes(b, X64_XMM0, 2);
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
        x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
        x64_pmullw_xx(b, X64_XMM3, X64_XMM1);
        x64_pmulhw_xx(b, X64_XMM0, X64_XMM1);
        x64_movdqa_xx(b, X64_XMM1, X64_XMM3);
        x64_punpckhwd_xx(b, X64_XMM1, X64_XMM0); /* lanes 4..7 int32 products */
        x64_punpcklwd_xx(b, X64_XMM3, X64_XMM0);
        x64_movdqa_xx(b, X64_XMM0, X64_XMM3);    /* lanes 0..3 int32 products */
        if (low == 33u) {
            x64_mov_ri32(b, X64_RAX, 0x4000);
            x64_movd_xr(b, X64_XMM5, X64_RAX);
            x64_pshufd_xx(b, X64_XMM5, X64_XMM5, 0);
            x64_paddd_xx(b, X64_XMM0, X64_XMM5);
            x64_paddd_xx(b, X64_XMM1, X64_XMM5);
        }
        x64_psrad_imm(b, X64_XMM0, 15);
        x64_psrad_imm(b, X64_XMM1, 15);
        x64_movdqa_xx(b, X64_XMM3, X64_XMM2);
        x64_punpcklwd_xx(b, X64_XMM3, X64_XMM3);
        x64_psrad_imm(b, X64_XMM3, 16);
        x64_movdqa_xx(b, X64_XMM4, X64_XMM2);
        x64_punpckhwd_xx(b, X64_XMM4, X64_XMM4);
        x64_psrad_imm(b, X64_XMM4, 16);
        x64_paddd_xx(b, X64_XMM0, X64_XMM3);
        x64_paddd_xx(b, X64_XMM1, X64_XMM4);
        x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
        x64_packssdw_xx(b, X64_XMM2, X64_XMM1);
        x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
        x64_pslld_imm(b, X64_XMM3, 16);
        x64_psrad_imm(b, X64_XMM3, 16);
        x64_pcmpeqd_xx(b, X64_XMM3, X64_XMM0);
        x64_movdqa_xx(b, X64_XMM4, X64_XMM1);
        x64_pslld_imm(b, X64_XMM4, 16);
        x64_psrad_imm(b, X64_XMM4, 16);
        x64_pcmpeqd_xx(b, X64_XMM4, X64_XMM1);
        x64_pand_xx(b, X64_XMM3, X64_XMM4);
        x64_pmovmskb_rx(b, X64_RAX, X64_XMM3);
        x64_cmp_ri32(b, X64_RAX, 0xFFFF);
        size_t j_nosat = x64_jcc_rel32(b, X64_CC_E);
        x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
        x64_patch_rel32(b, j_nosat, b->p);
        vmx_swap_lanes(b, X64_XMM2, 2);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM2);
        ctx->insns++;
        return 0;
    }
    if ((low == 38u || low == 40u) && b->has_ssse3) { /* vmsumuhm / vmsumshm */
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xc = vr_read(ctx, (int)creg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_movdqa_xx(b, X64_XMM2, xc);
        vmx_swap_lanes(b, X64_XMM0, 2);
        vmx_swap_lanes(b, X64_XMM1, 2);
        vmx_swap_lanes(b, X64_XMM2, 4);
        if (low == 40u) {
            x64_pmaddwd_xx(b, X64_XMM0, X64_XMM1);
        } else {
            x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
            x64_pmullw_xx(b, X64_XMM3, X64_XMM1);
            x64_pmulhuw_xx(b, X64_XMM0, X64_XMM1);
            x64_movdqa_xx(b, X64_XMM4, X64_XMM3);
            x64_punpcklwd_xx(b, X64_XMM4, X64_XMM0);
            x64_punpckhwd_xx(b, X64_XMM3, X64_XMM0);
            x64_phaddd_xx(b, X64_XMM4, X64_XMM3);
            x64_movdqa_xx(b, X64_XMM0, X64_XMM4);
        }
        x64_paddd_xx(b, X64_XMM0, X64_XMM2);
        vmx_swap_lanes(b, X64_XMM0, 4);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }
    if ((low == 36u || low == 37u) && b->has_ssse3) { /* vmsumubm / vmsummbm (modulo) */
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xc = vr_read(ctx, (int)creg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
        if (low == 37u) {
            x64_punpcklbw_xx(b, X64_XMM3, X64_XMM3);
            x64_psraw_imm(b, X64_XMM3, 8);
            x64_punpckhbw_xx(b, X64_XMM0, X64_XMM0);
            x64_psraw_imm(b, X64_XMM0, 8);
        } else {
            x64_punpcklbw_xx(b, X64_XMM3, X64_XMM5);
            x64_punpckhbw_xx(b, X64_XMM0, X64_XMM5);
        }
        x64_movdqa_xx(b, X64_XMM4, X64_XMM1);
        x64_punpcklbw_xx(b, X64_XMM4, X64_XMM5);
        x64_punpckhbw_xx(b, X64_XMM1, X64_XMM5);
        x64_pmaddwd_xx(b, X64_XMM3, X64_XMM4);
        x64_pmaddwd_xx(b, X64_XMM0, X64_XMM1);
        x64_phaddd_xx(b, X64_XMM3, X64_XMM0);
        x64_movdqa_xx(b, X64_XMM2, xc);
        vmx_swap_lanes(b, X64_XMM2, 4);
        x64_paddd_xx(b, X64_XMM3, X64_XMM2);
        vmx_swap_lanes(b, X64_XMM3, 4);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM3);
        ctx->insns++;
        return 0;
    }
    if (xo == 0x30eu && b->has_ssse3 && b->has_sse41) { /* vpkpx */
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        vmx_swap_lanes(b, X64_XMM0, 4);
        vmx_swap_lanes(b, X64_XMM1, 4);
        x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
        x64_movdqa_xx(b, X64_XMM3, X64_XMM1);
        x64_psrld_imm(b, X64_XMM2, 9);
        x64_psrld_imm(b, X64_XMM3, 9);
        vmx_splat_eax(b, X64_XMM4, 0xFC00u);
        x64_pand_xx(b, X64_XMM2, X64_XMM4);
        x64_pand_xx(b, X64_XMM3, X64_XMM4);
        x64_psrld_imm(b, X64_XMM0, 3);
        x64_psrld_imm(b, X64_XMM1, 3);
        vmx_splat_eax(b, X64_XMM4, 0x1Fu);
        x64_movdqa_xx(b, X64_XMM5, X64_XMM0);
        x64_pand_xx(b, X64_XMM5, X64_XMM4);
        x64_por_xx(b, X64_XMM2, X64_XMM5);
        x64_movdqa_xx(b, X64_XMM5, X64_XMM1);
        x64_pand_xx(b, X64_XMM5, X64_XMM4);
        x64_por_xx(b, X64_XMM3, X64_XMM5);
        x64_psrld_imm(b, X64_XMM0, 3);
        x64_psrld_imm(b, X64_XMM1, 3);
        vmx_splat_eax(b, X64_XMM4, 0x3E0u);
        x64_pand_xx(b, X64_XMM0, X64_XMM4);
        x64_pand_xx(b, X64_XMM1, X64_XMM4);
        x64_por_xx(b, X64_XMM2, X64_XMM0);
        x64_por_xx(b, X64_XMM3, X64_XMM1);
        x64_packusdw_xx(b, X64_XMM2, X64_XMM3);
        vmx_swap_lanes(b, X64_XMM2, 2);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM2);
        ctx->insns++;
        return 0;
    }
    if ((xo == 0x20e || xo == 0x24e || xo == 0x28e || xo == 0x2ce) && b->has_ssse3 && b->has_sse41) {
        int xb = vr_read(ctx, (int)breg);
        int half = !!(xo & 0x40u), lo = !!(xo & 0x80u);
        x64_movdqa_xx(b, X64_XMM0, xb);
        if (lo)
            x64_psrldq_imm(b, X64_XMM0, 8);
        if (half) {
            x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev16));
            x64_pmovsxwd_xx(b, X64_XMM0, X64_XMM0);
            x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        } else {
            x64_pmovsxbw_xx(b, X64_XMM0, X64_XMM0);
            x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev16));
        }
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* Integer add/sub modulo (vaddubm/hm/wm, vsububm/hm/wm) & saturating 8/16/32 (vadd*s, vsub*s) */
    if ((xo & 63u) == 0u && lane < 3u &&
        (family == 0x000 || family == 0x400 ||
         ((lane < 2u || b->has_sse41) && (family == 0x200 || family == 0x300 || family == 0x600 || family == 0x700))) &&
        (n == 1 || b->has_ssse3)) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        vmx_swap_lanes(b, X64_XMM0, (int)n);
        vmx_swap_lanes(b, X64_XMM1, (int)n);
        int is_sat = (family & 0x200u) != 0;
        int is_sub = (family & 0x400u) != 0;
        int is_sgn = (family & 0x100u) != 0;
        if (!is_sat) {
            if (!is_sub) {
                if (lane == 0) x64_paddb_xx(b, X64_XMM0, X64_XMM1);
                else if (lane == 1) x64_paddw_xx(b, X64_XMM0, X64_XMM1);
                else x64_paddd_xx(b, X64_XMM0, X64_XMM1);
            } else {
                if (lane == 0) x64_psubb_xx(b, X64_XMM0, X64_XMM1);
                else if (lane == 1) x64_psubw_xx(b, X64_XMM0, X64_XMM1);
                else x64_psubd_xx(b, X64_XMM0, X64_XMM1);
            }
        } else if (lane == 2) {
            if (is_sgn) {
                x64_movdqa_xx(b, X64_XMM2, X64_XMM1);
                x64_movdqa_xx(b, X64_XMM1, X64_XMM0); /* a */
                x64_movdqa_xx(b, X64_XMM3, X64_XMM1);
                if (!is_sub) x64_paddd_xx(b, X64_XMM3, X64_XMM2);
                else x64_psubd_xx(b, X64_XMM3, X64_XMM2);
                x64_movdqa_xx(b, X64_XMM4, X64_XMM1);
                x64_pxor_xx(b, X64_XMM4, X64_XMM2);
                if (!is_sub)
                    x64_pxor_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(allff));
                x64_movdqa_xx(b, X64_XMM5, X64_XMM1);
                x64_pxor_xx(b, X64_XMM5, X64_XMM3);
                x64_pand_xx(b, X64_XMM4, X64_XMM5);
                x64_psrad_imm(b, X64_XMM4, 31);
                x64_movdqa_xx(b, X64_XMM0, X64_XMM4); /* implicit mask for pblendvb */
                x64_movdqa_xx(b, X64_XMM4, X64_XMM3);
                x64_psrad_imm(b, X64_XMM4, 31);
                x64_pxor_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(sign32));
                x64_pblendvb_xx(b, X64_XMM3, X64_XMM4);
                x64_ptest_xx(b, X64_XMM0, X64_XMM0);
                size_t jno = x64_jcc_rel32(b, X64_CC_Z);
                x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
                x64_patch_rel32(b, jno, b->p);
                x64_movdqa_xx(b, X64_XMM0, X64_XMM3);
            } else if (!is_sub) { /* vadduws */
                x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
                x64_paddd_xx(b, X64_XMM2, X64_XMM1);
                x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
                x64_pmaxud_xx(b, X64_XMM3, X64_XMM2);
                x64_pcmpeqd_xx(b, X64_XMM3, X64_XMM2);
                x64_pxor_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(allff));
                x64_por_xx(b, X64_XMM2, X64_XMM3);
                x64_ptest_xx(b, X64_XMM3, X64_XMM3);
                size_t jno = x64_jcc_rel32(b, X64_CC_Z);
                x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
                x64_patch_rel32(b, jno, b->p);
                x64_movdqa_xx(b, X64_XMM0, X64_XMM2);
            } else { /* vsubuws */
                x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
                x64_psubd_xx(b, X64_XMM2, X64_XMM1);
                x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
                x64_pmaxud_xx(b, X64_XMM3, X64_XMM1);
                x64_pcmpeqd_xx(b, X64_XMM3, X64_XMM0);
                x64_pand_xx(b, X64_XMM2, X64_XMM3);
                x64_pxor_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(allff));
                x64_ptest_xx(b, X64_XMM3, X64_XMM3);
                size_t jno = x64_jcc_rel32(b, X64_CC_Z);
                x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
                x64_patch_rel32(b, jno, b->p);
                x64_movdqa_xx(b, X64_XMM0, X64_XMM2);
            }
        } else {
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            if (!is_sub) {
                if (lane == 0) {
                    x64_paddb_xx(b, X64_XMM2, X64_XMM1);
                    if (is_sgn) x64_paddsb_xx(b, X64_XMM0, X64_XMM1);
                    else x64_paddusb_xx(b, X64_XMM0, X64_XMM1);
                    x64_pcmpeqb_xx(b, X64_XMM2, X64_XMM0);
                } else {
                    x64_paddw_xx(b, X64_XMM2, X64_XMM1);
                    if (is_sgn) x64_paddsw_xx(b, X64_XMM0, X64_XMM1);
                    else x64_paddusw_xx(b, X64_XMM0, X64_XMM1);
                    x64_pcmpeqw_xx(b, X64_XMM2, X64_XMM0);
                }
            } else {
                if (lane == 0) {
                    x64_psubb_xx(b, X64_XMM2, X64_XMM1);
                    if (is_sgn) x64_psubsb_xx(b, X64_XMM0, X64_XMM1);
                    else x64_psubusb_xx(b, X64_XMM0, X64_XMM1);
                    x64_pcmpeqb_xx(b, X64_XMM2, X64_XMM0);
                } else {
                    x64_psubw_xx(b, X64_XMM2, X64_XMM1);
                    if (is_sgn) x64_psubsw_xx(b, X64_XMM0, X64_XMM1);
                    else x64_psubusw_xx(b, X64_XMM0, X64_XMM1);
                    x64_pcmpeqw_xx(b, X64_XMM2, X64_XMM0);
                }
            }
            x64_pmovmskb_rx(b, X64_RAX, X64_XMM2);
            x64_cmp_ri32(b, X64_RAX, 0xFFFF);
            size_t jno = x64_jcc_rel32(b, X64_CC_E);
            x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
            x64_patch_rel32(b, jno, b->p);
        }
        vmx_swap_lanes(b, X64_XMM0, (int)n);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* Min/Max/Avg: vmaxu*, vmaxs*, vminu*, vmins*, vavgub/uh/sb/sh */
    if ((xo & 63u) == 2u && lane < 3u && family <= 0x502u && (n == 1 || b->has_ssse3)) {
        if (family <= 0x302u && (lane == 0 || lane == 1 || b->has_sse41)) {
            int xa = vr_read(ctx, (int)a);
            int xb = vr_read(ctx, (int)breg);
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_movdqa_xx(b, X64_XMM1, xb);
            vmx_swap_lanes(b, X64_XMM0, (int)n);
            vmx_swap_lanes(b, X64_XMM1, (int)n);
            if (family == 0x002u) {
                if (lane == 0) x64_pmaxub_xx(b, X64_XMM0, X64_XMM1);
                else if (lane == 1) x64_pmaxuw_xx(b, X64_XMM0, X64_XMM1);
                else x64_pmaxud_xx(b, X64_XMM0, X64_XMM1);
            } else if (family == 0x102u) {
                if (lane == 0) x64_pmaxsb_xx(b, X64_XMM0, X64_XMM1);
                else if (lane == 1) x64_pmaxsw_xx(b, X64_XMM0, X64_XMM1);
                else x64_pmaxsd_xx(b, X64_XMM0, X64_XMM1);
            } else if (family == 0x202u) {
                if (lane == 0) x64_pminub_xx(b, X64_XMM0, X64_XMM1);
                else if (lane == 1) x64_pminuw_xx(b, X64_XMM0, X64_XMM1);
                else x64_pminud_xx(b, X64_XMM0, X64_XMM1);
            } else {
                if (lane == 0) x64_pminsb_xx(b, X64_XMM0, X64_XMM1);
                else if (lane == 1) x64_pminsw_xx(b, X64_XMM0, X64_XMM1);
                else x64_pminsd_xx(b, X64_XMM0, X64_XMM1);
            }
            vmx_swap_lanes(b, X64_XMM0, (int)n);
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
        if ((family == 0x402u || family == 0x502u) && lane < 2u) {
            int xa = vr_read(ctx, (int)a);
            int xb = vr_read(ctx, (int)breg);
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_movdqa_xx(b, X64_XMM1, xb);
            vmx_swap_lanes(b, X64_XMM0, (int)n);
            vmx_swap_lanes(b, X64_XMM1, (int)n);
            if (family == 0x502u) {
                int32_t soff = lane == 0 ? VMX_CONST_OFF(sign8) : VMX_CONST_OFF(sign16);
                x64_pxor_xm(b, X64_XMM0, X64_R12, soff);
                x64_pxor_xm(b, X64_XMM1, X64_R12, soff);
                if (lane == 0) x64_pavgb_xx(b, X64_XMM0, X64_XMM1);
                else x64_pavgw_xx(b, X64_XMM0, X64_XMM1);
                x64_pxor_xm(b, X64_XMM0, X64_R12, soff);
            } else {
                if (lane == 0) x64_pavgb_xx(b, X64_XMM0, X64_XMM1);
                else x64_pavgw_xx(b, X64_XMM0, X64_XMM1);
            }
            vmx_swap_lanes(b, X64_XMM0, (int)n);
            int xd = vr_write(ctx, (int)d);
            x64_movdqa_xx(b, xd, X64_XMM0);
            ctx->insns++;
            return 0;
        }
    }

    /* Widening Integer Multiplies: vmul[eo][us][bh] */
    if ((xo & 63u) == 8u && lane < 2u && family <= 0x308u && b->has_ssse3 && (lane == 0u || b->has_sse41)) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int is_even = (family & 0x200u) != 0;
        int is_sgn = (family & 0x100u) != 0;
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        if (lane == 0u) {
            /* Even byte c->vr[2*i] is low byte of LE word; odd c->vr[2*i+1] is high byte. */
            if (is_even) {
                if (is_sgn) {
                    x64_psllw_imm(b, X64_XMM0, 8);
                    x64_psllw_imm(b, X64_XMM1, 8);
                    x64_psraw_imm(b, X64_XMM0, 8);
                    x64_psraw_imm(b, X64_XMM1, 8);
                } else {
                    x64_pand_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(mask8_lo));
                    x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(mask8_lo));
                }
            } else {
                if (is_sgn) {
                    x64_psraw_imm(b, X64_XMM0, 8);
                    x64_psraw_imm(b, X64_XMM1, 8);
                } else {
                    x64_psrlw_imm(b, X64_XMM0, 8);
                    x64_psrlw_imm(b, X64_XMM1, 8);
                }
            }
            x64_pmullw_xx(b, X64_XMM0, X64_XMM1);
            vmx_swap_lanes(b, X64_XMM0, 2);
        } else {
            /* rev32 puts big-endian even halfword in bits 16..31 and odd halfword in bits 0..15. */
            vmx_swap_lanes(b, X64_XMM0, 4);
            vmx_swap_lanes(b, X64_XMM1, 4);
            if (is_even) {
                if (is_sgn) {
                    x64_psrad_imm(b, X64_XMM0, 16);
                    x64_psrad_imm(b, X64_XMM1, 16);
                } else {
                    x64_psrld_imm(b, X64_XMM0, 16);
                    x64_psrld_imm(b, X64_XMM1, 16);
                }
            } else {
                if (is_sgn) {
                    x64_pslld_imm(b, X64_XMM0, 16);
                    x64_pslld_imm(b, X64_XMM1, 16);
                    x64_psrad_imm(b, X64_XMM0, 16);
                    x64_psrad_imm(b, X64_XMM1, 16);
                } else {
                    x64_pand_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(mask16_lo));
                    x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(mask16_lo));
                }
            }
            x64_pmulld_xx(b, X64_XMM0, X64_XMM1);
            vmx_swap_lanes(b, X64_XMM0, 4);
        }
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* Integer Compares (vcmpequ*, vcmpgtu*, vcmpgts*, optional Rc=1 CR6 update) */
    unsigned cmp = xo & ~0x400u, cb = cmp & ~0xC0u, cmp_lane = (cmp >> 6) & 3u;
    if ((cmp & 63u) == 6u && cmp_lane < 3u && (cb == 6u || cb == 0x206u || cb == 0x306u) &&
        (cmp_lane == 0 || b->has_ssse3)) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        if (cb == 6u) {
            if (cmp_lane == 0) x64_pcmpeqb_xx(b, X64_XMM0, X64_XMM1);
            else if (cmp_lane == 1) x64_pcmpeqw_xx(b, X64_XMM0, X64_XMM1);
            else x64_pcmpeqd_xx(b, X64_XMM0, X64_XMM1);
        } else {
            vmx_swap_lanes(b, X64_XMM0, 1 << cmp_lane);
            vmx_swap_lanes(b, X64_XMM1, 1 << cmp_lane);
            if (cb == 0x206u) {
                int32_t soff = cmp_lane == 0 ? VMX_CONST_OFF(sign8)
                             : cmp_lane == 1 ? VMX_CONST_OFF(sign16)
                                             : VMX_CONST_OFF(sign32);
                x64_pxor_xm(b, X64_XMM0, X64_R12, soff);
                x64_pxor_xm(b, X64_XMM1, X64_R12, soff);
            }
            if (cmp_lane == 0) x64_pcmpgtb_xx(b, X64_XMM0, X64_XMM1);
            else if (cmp_lane == 1) x64_pcmpgtw_xx(b, X64_XMM0, X64_XMM1);
            else x64_pcmpgtd_xx(b, X64_XMM0, X64_XMM1);
        }
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        if (xo & 0x400u)
            vmx_emit_cr6_all_none(ctx, xd);
        ctx->insns++;
        return 0;
    }

    /* 128-bit whole-register bit shift: vsl (0x1c4) / vsr (0x2c4) by vB[15] & 7 */
    if (xo == 0x1c4 || xo == 0x2c4) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_psrldq_imm(b, X64_XMM1, 12);
        x64_movd_rx(b, X64_RCX, X64_XMM1);
        x64_shr_ri32(b, X64_RCX, 24);
        x64_and_ri32(b, X64_RCX, 7);
        x64_movq_rx(b, X64_RAX, xa);
        x64_bswap64(b, X64_RAX);
        x64_movhlps_xx(b, X64_XMM0, xa);
        x64_movq_rx(b, X64_RDX, X64_XMM0);
        x64_bswap64(b, X64_RDX);
        if (xo == 0x1c4) {
            x64_shld_r64_cl(b, X64_RAX, X64_RDX);
            x64_shl_cl64(b, X64_RDX);
        } else {
            x64_shrd_r64_cl(b, X64_RDX, X64_RAX);
            x64_shr_cl64(b, X64_RAX);
        }
        x64_bswap64(b, X64_RAX);
        x64_bswap64(b, X64_RDX);
        x64_movq_xr(b, X64_XMM0, X64_RAX);
        x64_movq_xr(b, X64_XMM1, X64_RDX);
        x64_punpcklqdq_xx(b, X64_XMM0, X64_XMM1);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* 8-bit Shifts & Rotates (vrlb/vslb/vsrb/vsrab): uniform shift count fast path, inline staged per-lane path if
     * heterogeneous */
    if ((xo & 63u) == 4u && lane == 0 &&
        (family == 4u || family == 0x104u || family == 0x204u || family == 0x304u)) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(mask7));
        x64_movd_rx(b, X64_RCX, X64_XMM1);
        x64_and_ri32(b, X64_RCX, 7);
        x64_imul_rri32(b, X64_RAX, X64_RCX, 0x01010101);
        x64_movd_xr(b, X64_XMM2, X64_RAX);
        x64_pshufd_xx(b, X64_XMM2, X64_XMM2, 0);
        x64_pcmpeqb_xx(b, X64_XMM2, X64_XMM1);
        x64_pmovmskb_rx(b, X64_RAX, X64_XMM2);
        x64_cmp_ri32(b, X64_RAX, 0xFFFF);
        size_t j_het = x64_jcc_rel32(b, X64_CC_NE);

        /* Uniform byte shift count in ECX (0..7) */
        x64_movd_xr(b, X64_XMM1, X64_RCX);
        if (family == 0x104u) { /* vslb */
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_psllw_xx(b, X64_XMM0, X64_XMM1);
            x64_mov_ri32(b, X64_RDX, 0xFF);
            x64_shl_cl32(b, X64_RDX);
            x64_and_ri32(b, X64_RDX, 0xFF);
            x64_imul_rri32(b, X64_RDX, X64_RDX, 0x01010101);
            x64_movd_xr(b, X64_XMM2, X64_RDX);
            x64_pshufd_xx(b, X64_XMM2, X64_XMM2, 0);
            x64_pand_xx(b, X64_XMM0, X64_XMM2);
            x64_movdqa_xx(b, xd, X64_XMM0);
        } else if (family == 0x204u) { /* vsrb */
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_psrlw_xx(b, X64_XMM0, X64_XMM1);
            x64_mov_ri32(b, X64_RDX, 0xFF);
            x64_shr_cl32(b, X64_RDX);
            x64_imul_rri32(b, X64_RDX, X64_RDX, 0x01010101);
            x64_movd_xr(b, X64_XMM2, X64_RDX);
            x64_pshufd_xx(b, X64_XMM2, X64_XMM2, 0);
            x64_pand_xx(b, X64_XMM0, X64_XMM2);
            x64_movdqa_xx(b, xd, X64_XMM0);
        } else if (family == 0x304u) { /* vsrab */
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_movdqa_xx(b, X64_XMM3, xa);
            x64_psraw_xx(b, X64_XMM0, X64_XMM1);
            x64_psllw_imm(b, X64_XMM3, 8);
            x64_psraw_xx(b, X64_XMM3, X64_XMM1);
            x64_psrlw_imm(b, X64_XMM3, 8);
            x64_movdqa_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(mask8_lo));
            x64_pandn_xx(b, X64_XMM2, X64_XMM0);
            x64_por_xx(b, X64_XMM2, X64_XMM3);
            x64_movdqa_xx(b, xd, X64_XMM2);
        } else { /* vrlb */
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_movdqa_xx(b, X64_XMM3, xa);
            x64_psllw_xx(b, X64_XMM0, X64_XMM1);
            x64_mov_ri32(b, X64_RDX, 0xFF);
            x64_shl_cl32(b, X64_RDX);
            x64_and_ri32(b, X64_RDX, 0xFF);
            x64_imul_rri32(b, X64_RDX, X64_RDX, 0x01010101);
            x64_movd_xr(b, X64_XMM2, X64_RDX);
            x64_pshufd_xx(b, X64_XMM2, X64_XMM2, 0);
            x64_pand_xx(b, X64_XMM0, X64_XMM2);
            x64_mov_ri32(b, X64_RAX, 8);
            x64_sub_rr32(b, X64_RAX, X64_RCX);
            x64_and_ri32(b, X64_RAX, 7);
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            x64_movd_xr(b, X64_XMM1, X64_RCX);
            x64_psrlw_xx(b, X64_XMM3, X64_XMM1);
            x64_mov_ri32(b, X64_RDX, 0xFF);
            x64_shr_cl32(b, X64_RDX);
            x64_imul_rri32(b, X64_RDX, X64_RDX, 0x01010101);
            x64_movd_xr(b, X64_XMM2, X64_RDX);
            x64_pshufd_xx(b, X64_XMM2, X64_XMM2, 0);
            x64_pand_xx(b, X64_XMM3, X64_XMM2);
            x64_por_xx(b, X64_XMM0, X64_XMM3);
            x64_movdqa_xx(b, xd, X64_XMM0);
        }
        size_t j_done = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_het, b->p);
        x64_movdqa_xx(b, X64_XMM0, xa);
        vmx_emit_var_shift(b, family, 0);
        x64_movdqa_xx(b, xd, X64_XMM0);
        x64_patch_rel32(b, j_done, b->p);
        ctx->insns++;
        return 0;
    }

    /* 16-bit and 32-bit Shifts & Rotates: uniform shift count fast path, inline staged per-lane path if heterogeneous */
    if ((xo & 63u) == 4u && (lane == 1 || lane == 2) &&
        (family == 4u || family == 0x104u || family == 0x204u || family == 0x304u) && b->has_ssse3) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, X64_XMM1, xb);
        vmx_swap_lanes(b, X64_XMM1, (int)n);
        if (lane == 1) {
            x64_psllw_imm(b, X64_XMM1, 12);
            x64_psrlw_imm(b, X64_XMM1, 12);
            x64_movd_rx(b, X64_RAX, X64_XMM1);
            x64_movzx_r32_r16(b, X64_RAX, X64_RAX);
            x64_imul_rri32(b, X64_RCX, X64_RAX, 0x00010001);
            x64_movd_xr(b, X64_XMM2, X64_RCX);
            x64_pshufd_xx(b, X64_XMM2, X64_XMM2, 0);
            x64_pcmpeqw_xx(b, X64_XMM2, X64_XMM1);
        } else {
            x64_pslld_imm(b, X64_XMM1, 27);
            x64_psrld_imm(b, X64_XMM1, 27);
            x64_pshufd_xx(b, X64_XMM2, X64_XMM1, 0);
            x64_pcmpeqd_xx(b, X64_XMM2, X64_XMM1);
            x64_movd_rx(b, X64_RAX, X64_XMM1);
        }
        x64_pmovmskb_rx(b, X64_RCX, X64_XMM2);
        x64_cmp_ri32(b, X64_RCX, 0xFFFF);
        size_t j_het = x64_jcc_rel32(b, X64_CC_NE);

        /* Uniform shift: RAX = shift amount (low 4 or 5 bits). Isolate low 32 bits in XMM1! */
        x64_mov_rr32(b, X64_RAX, X64_RAX);
        x64_and_ri32(b, X64_RAX, lane == 1 ? 15 : 31);
        x64_movd_xr(b, X64_XMM1, X64_RAX);
        x64_movdqa_xx(b, X64_XMM0, xa);
        vmx_swap_lanes(b, X64_XMM0, (int)n);
        if (family == 0x104u) {
            if (lane == 1) x64_psllw_xx(b, X64_XMM0, X64_XMM1);
            else x64_pslld_xx(b, X64_XMM0, X64_XMM1);
        } else if (family == 0x204u) {
            if (lane == 1) x64_psrlw_xx(b, X64_XMM0, X64_XMM1);
            else x64_psrld_xx(b, X64_XMM0, X64_XMM1);
        } else if (family == 0x304u) {
            if (lane == 1) x64_psraw_xx(b, X64_XMM0, X64_XMM1);
            else x64_psrad_xx(b, X64_XMM0, X64_XMM1);
        } else { /* rotate left */
            x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
            x64_mov_ri32(b, X64_RDX, lane == 1 ? 16 : 32);
            x64_sub_rr32(b, X64_RDX, X64_RAX);
            x64_movd_xr(b, X64_XMM2, X64_RDX);
            if (lane == 1) {
                x64_psllw_xx(b, X64_XMM0, X64_XMM1);
                x64_psrlw_xx(b, X64_XMM3, X64_XMM2);
            } else {
                x64_pslld_xx(b, X64_XMM0, X64_XMM1);
                x64_psrld_xx(b, X64_XMM3, X64_XMM2);
            }
            x64_por_xx(b, X64_XMM0, X64_XMM3);
        }
        size_t j_done = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_het, b->p);
        x64_movdqa_xx(b, X64_XMM0, xa);
        vmx_swap_lanes(b, X64_XMM0, (int)n);
        vmx_emit_var_shift(b, family, lane);
        x64_patch_rel32(b, j_done, b->p);
        vmx_swap_lanes(b, X64_XMM0, (int)n);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* Vector Float Comparisons: vcmpeqfp/vcmpgefp/vcmpgtfp/vcmpbfp[.] */
    unsigned fop = xo & 0x3FFu;
    if ((fop == 0x0C6u || fop == 0x1C6u || fop == 0x2C6u || fop == 0x3C6u) && b->has_ssse3) {
        if (ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xd = vr_write(ctx, (int)d);
        X64Stub *st = add_stub(ctx, STUB_VMX_HELPER);
        st->insn = in;
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pshufb_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(rev32));
        /* If NJ (VSCR bit 16) is enabled and any lane is subnormal (non-zero with exp==0), fall back to ppc_altivec. */
        x64_test_mi32(b, X64_RBP, CPU_OFF(vscr), 0x10000);
        size_t j_no_nj = x64_jcc_rel32(b, X64_CC_Z);
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
        x64_pand_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(abs32_le));
        x64_movdqa_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(min_norm32_le));
        x64_pcmpgtd_xx(b, X64_XMM3, X64_XMM2);
        x64_pand_xx(b, X64_XMM3, X64_XMM2);
        x64_por_xx(b, X64_XMM5, X64_XMM3);
        x64_movdqa_xx(b, X64_XMM2, X64_XMM1);
        x64_pand_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(abs32_le));
        x64_movdqa_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(min_norm32_le));
        x64_pcmpgtd_xx(b, X64_XMM3, X64_XMM2);
        x64_pand_xx(b, X64_XMM3, X64_XMM2);
        x64_por_xx(b, X64_XMM5, X64_XMM3);
        if (b->has_sse41) {
            x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        } else {
            x64_pmovmskb_rx(b, X64_RAX, X64_XMM5);
            x64_test_rr32(b, X64_RAX, X64_RAX);
        }
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
        x64_patch_rel32(b, j_no_nj, b->p);

        if (fop == 0x0C6u) { /* vcmpeqfp */
            x64_cmpps_xx(b, X64_XMM0, X64_XMM1, 0);
            x64_movdqa_xx(b, xd, X64_XMM0);
            if (xo & 0x400u)
                vmx_emit_cr6_all_none(ctx, xd);
        } else if (fop == 0x2C6u) { /* vcmpgtfp: vb < va (ordered LT with swapped operands) */
            x64_cmpps_xx(b, X64_XMM1, X64_XMM0, 1); /* LT */
            x64_movdqa_xx(b, xd, X64_XMM1);
            if (xo & 0x400u)
                vmx_emit_cr6_all_none(ctx, xd);
        } else if (fop == 0x1C6u) { /* vcmpgefp: vb <= va (ordered LE with swapped operands) */
            x64_cmpps_xx(b, X64_XMM1, X64_XMM0, 2); /* LE */
            x64_movdqa_xx(b, xd, X64_XMM1);
            if (xo & 0x400u)
                vmx_emit_cr6_all_none(ctx, xd);
        } else { /* vcmpbfp */
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_cmpps_xx(b, X64_XMM2, X64_XMM1, 6); /* NLE: !(va <= vb) */
            x64_pand_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(sign32));
            x64_pxor_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(sign32)); /* -vb */
            x64_cmpps_xx(b, X64_XMM1, X64_XMM0, 6); /* NLE: !(-vb <= va) */
            x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(sign32));
            x64_psrld_imm(b, X64_XMM1, 1); /* bit 30 */
            x64_por_xx(b, X64_XMM2, X64_XMM1);
            x64_movdqa_xx(b, X64_XMM0, X64_XMM2);
            x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
            x64_movdqa_xx(b, xd, X64_XMM0);
            if (xo & 0x400u) {
                /* CR6 = cr_make(0, 0, inbounds, 0) where inbounds == (all 4 words == 0) */
                x64_pxor_xx(b, X64_XMM4, X64_XMM4);
                x64_pcmpeqd_xx(b, X64_XMM4, X64_XMM2);
                x64_pmovmskb_rx(b, X64_RAX, X64_XMM4);
                x64_mov_ri64(b, X64_RDX, cr_make(0, 0, 0, 0));
                x64_mov_ri64(b, X64_RSI, cr_make(0, 0, 1, 0));
                x64_cmp_ri32(b, X64_RAX, 0xFFFF);
                x64_cmovcc_rr64(b, X64_CC_E, X64_RDX, X64_RSI);
                x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8 * 6, X64_RDX);
            }
        }
        st->resume = b->p;
        ctx->insns++;
        return 0;
    }

    /* Vector Float Binary: vaddfp(0x00a), vsubfp(0x04a), vmaxfp(0x40a), vminfp(0x44a) */
    if ((xo == 0x00a || xo == 0x04a || xo == 0x40a || xo == 0x44a) && b->has_ssse3 && b->has_sse41) {
        if (ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        int slot_d = -1;
        int xd = vr_write_nodirty(ctx, (int)d, &slot_d);
        X64Stub *st = add_stub(ctx, STUB_VMX_HELPER);
        st->insn = in;
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pshufb_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(rev32));
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM2, X64_XMM3);
        emit_vmx_accum_bad_f32(b, X64_XMM1, X64_XMM5, X64_XMM2, X64_XMM3);
        x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);

        if (xo == 0x00a || xo == 0x04a) {
            if (xo == 0x00a) x64_addps_xx(b, X64_XMM0, X64_XMM1);
            else x64_subps_xx(b, X64_XMM0, X64_XMM1);
            x64_pxor_xx(b, X64_XMM5, X64_XMM5);
            emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM2, X64_XMM3);
            x64_ptest_xx(b, X64_XMM5, X64_XMM5);
            st->has_jcc2 = 1;
            st->jcc2 = x64_jcc_rel32(b, X64_CC_NZ);
        } else if (xo == 0x40a) { /* vmaxfp preserving +-0.0f: (a & b on zeros) */
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_maxps_xx(b, X64_XMM0, X64_XMM1);
            x64_maxps_xx(b, X64_XMM1, X64_XMM2);
            x64_pand_xx(b, X64_XMM0, X64_XMM1);
        } else { /* vminfp preserving +-0.0f: (a | b on zeros) */
            x64_movdqa_xx(b, X64_XMM2, X64_XMM0);
            x64_minps_xx(b, X64_XMM0, X64_XMM1);
            x64_minps_xx(b, X64_XMM1, X64_XMM2);
            x64_por_xx(b, X64_XMM0, X64_XMM1);
        }

        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->vr_slot_dirty[slot_d] = 1;
        st->resume = b->p;
        ctx->insns++;
        return 0;
    }

    /* Vector Integer-to-Float: vcfux (0x30a), vcfsx (0x34a) — never subnormal/Inf/NaN */
    if ((xo == 0x30a || xo == 0x34a) && b->has_ssse3) {
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xb);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        if (xo == 0x34a) {
            x64_cvtdq2ps_xx(b, X64_XMM0, X64_XMM0);
        } else {
            x64_movdqa_xx(b, X64_XMM1, X64_XMM0);
            x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(mask16_lo));
            x64_psrld_imm(b, X64_XMM0, 16);
            x64_cvtdq2ps_xx(b, X64_XMM1, X64_XMM1);
            x64_cvtdq2ps_xx(b, X64_XMM0, X64_XMM0);
            x64_movdqa_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(two16_f32));
            x64_mulps_xx(b, X64_XMM0, X64_XMM2);
            x64_addps_xx(b, X64_XMM0, X64_XMM1);
        }
        if (a != 0) {
            vmx_splat_eax(b, X64_XMM1, (127u - (uint32_t)a) << 23);
            x64_mulps_xx(b, X64_XMM0, X64_XMM1);
        }
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->insns++;
        return 0;
    }

    /* Vector Float Rounding: vrfin (0x20a), vrfiz (0x24a), vrfip (0x28a), vrfim (0x2ca) */
    if ((xo == 0x20a || xo == 0x24a || xo == 0x28a || xo == 0x2ca) && b->has_ssse3 && b->has_sse41) {
        if (ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xb);
        int slot_d = -1;
        int xd = vr_write_nodirty(ctx, (int)d, &slot_d);
        X64Stub *st = add_stub(ctx, STUB_VMX_HELPER);
        st->insn = in;
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM1, X64_XMM2);
        x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
        uint8_t rmode = (xo == 0x20a) ? 0x08u : (xo == 0x2ca) ? 0x09u : (xo == 0x28a) ? 0x0Au : 0x0Bu;
        x64_roundps_xx(b, X64_XMM0, X64_XMM0, rmode);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->vr_slot_dirty[slot_d] = 1;
        st->resume = b->p;
        ctx->insns++;
        return 0;
    }

    /* Vector Float-to-Integer Convert: vctuxs (0x38a), vctsxs (0x3ca) */
    if ((xo == 0x38a || xo == 0x3ca) && b->has_ssse3 && b->has_sse41) {
        if (ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xb);
        int slot_d = -1;
        int xd = vr_write_nodirty(ctx, (int)d, &slot_d);
        X64Stub *st = add_stub(ctx, STUB_VMX_HELPER);
        st->insn = in;
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM1, X64_XMM2);
        if (a != 0) {
            vmx_splat_eax(b, X64_XMM3, (127u + (uint32_t)a) << 23);
            x64_mulps_xx(b, X64_XMM0, X64_XMM3);
            emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM1, X64_XMM2);
        }
        x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
        if (xo == 0x3ca) {
            x64_cvttps2dq_xx(b, X64_XMM1, X64_XMM0);
            x64_movdqa_xx(b, X64_XMM2, X64_XMM1);
            x64_pcmpeqd_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(sign32));
            x64_ptest_xx(b, X64_XMM2, X64_XMM2);
            st->has_jcc2 = 1;
            st->jcc2 = x64_jcc_rel32(b, X64_CC_NZ);
            x64_movdqa_xx(b, X64_XMM0, X64_XMM1);
        } else {
            x64_pxor_xx(b, X64_XMM2, X64_XMM2);
            x64_cmpps_xx(b, X64_XMM2, X64_XMM0, 2); /* 0.0f <= x */
            x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
            x64_movdqa_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(two32_f32));
            x64_cmpps_xx(b, X64_XMM3, X64_XMM4, 1); /* x < 2^32 */
            x64_pand_xx(b, X64_XMM2, X64_XMM3);
            x64_pmovmskb_rx(b, X64_RAX, X64_XMM2);
            x64_cmp_ri32(b, X64_RAX, 0xFFFF);
            st->has_jcc2 = 1;
            st->jcc2 = x64_jcc_rel32(b, X64_CC_NE);

            x64_movdqa_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(two31_f32));
            x64_movdqa_xx(b, X64_XMM1, X64_XMM4);
            x64_cmpps_xx(b, X64_XMM1, X64_XMM0, 2); /* 2^31 <= x */
            x64_pand_xx(b, X64_XMM4, X64_XMM1);
            x64_subps_xx(b, X64_XMM0, X64_XMM4);
            x64_cvttps2dq_xx(b, X64_XMM0, X64_XMM0);
            x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(sign32));
            x64_pxor_xx(b, X64_XMM0, X64_XMM1);
        }
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_movdqa_xx(b, xd, X64_XMM0);
        ctx->vr_slot_dirty[slot_d] = 1;
        st->resume = b->p;
        ctx->insns++;
        return 0;
    }

    /* vrefp (0x10a): 1.0f / b on every input. divps matches the interpreter's NaN propagation (b | quiet bit) and
     * Inf/zero results; VSCR[NJ] flushes denormal inputs and outputs to signed zero exactly as vf_bits/fv. */
    if (xo == 0x10a && b->has_ssse3) {
        int xb = vr_read(ctx, (int)breg);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, X64_XMM0, xb);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_test_mi32(b, X64_RBP, CPU_OFF(vscr), 0x10000);
        size_t j_nj0 = x64_jcc_rel32(b, X64_CC_Z);
        vmx_flush_denorm_f32(b, X64_XMM0, X64_XMM2, X64_XMM3);
        x64_movdqa_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(one_f32));
        x64_divps_xx(b, X64_XMM1, X64_XMM0);
        vmx_flush_denorm_f32(b, X64_XMM1, X64_XMM2, X64_XMM3);
        size_t j_out = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_nj0, b->p);
        x64_movdqa_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(one_f32));
        x64_divps_xx(b, X64_XMM1, X64_XMM0);
        x64_patch_rel32(b, j_out, b->p);
        x64_pshufb_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(rev32));
        x64_movdqa_xx(b, xd, X64_XMM1);
        ctx->insns++;
        return 0;
    }

    /* Vector Float Estimates: vrsqrtefp (0x14a) */
    if (xo == 0x14a && b->has_ssse3 && b->has_sse41) {
        if (ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        int xb = vr_read(ctx, (int)breg);
        x64_movdqa_xx(b, X64_XMM0, xb);
        int slot_d = -1;
        int xd = vr_write_nodirty(ctx, (int)d, &slot_d);
        X64Stub *st = add_stub(ctx, STUB_VMX_HELPER);
        st->insn = in;
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM1, X64_XMM2);
        if (xo == 0x10a) {
            x64_movdqa_xx(b, X64_XMM1, X64_XMM0);
            x64_pand_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(abs32_le));
            x64_pxor_xx(b, X64_XMM2, X64_XMM2);
            x64_pcmpeqd_xx(b, X64_XMM1, X64_XMM2);
            x64_por_xx(b, X64_XMM5, X64_XMM1);
        } else {
            x64_movdqa_xx(b, X64_XMM1, X64_XMM0);
            x64_pxor_xx(b, X64_XMM2, X64_XMM2);
            x64_cmpps_xx(b, X64_XMM1, X64_XMM2, 2); /* b <= 0.0f */
            x64_por_xx(b, X64_XMM5, X64_XMM1);
        }
        x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
        x64_movdqa_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(one_f32));
        if (xo == 0x10a) {
            x64_divps_xx(b, X64_XMM1, X64_XMM0);
        } else {
            x64_sqrtps_xx(b, X64_XMM0, X64_XMM0);
            x64_divps_xx(b, X64_XMM1, X64_XMM0);
        }
        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        emit_vmx_accum_bad_f32(b, X64_XMM1, X64_XMM5, X64_XMM2, X64_XMM3);
        x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        st->has_jcc2 = 1;
        st->jcc2 = x64_jcc_rel32(b, X64_CC_NZ);
        x64_pshufb_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(rev32));
        x64_movdqa_xx(b, xd, X64_XMM1);
        ctx->vr_slot_dirty[slot_d] = 1;
        st->resume = b->p;
        ctx->insns++;
        return 0;
    }

    /* Vector FMA: vmaddfp (low=46), vnmsubfp (low=47). Hardware FMA3 if available, else SSE2 double + tie guard. */
    if ((low == 46 || low == 47) && b->has_ssse3 && b->has_sse41) {
        if (!b->has_fma3 && ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xc = vr_read(ctx, (int)creg);
        int xd = vr_write(ctx, (int)d);
        X64Stub *st = NULL;
        size_t j_slow1 = 0, j_slow2 = 0;
        if (!b->has_fma3) {
            st = add_stub(ctx, STUB_VMX_HELPER);
            st->insn = in;
        }
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_movdqa_xx(b, X64_XMM1, xb);
        x64_movdqa_xx(b, X64_XMM2, xc);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pshufb_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(rev32));
        x64_pshufb_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(rev32));

        x64_pxor_xx(b, X64_XMM5, X64_XMM5);
        emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM3, X64_XMM4);
        emit_vmx_accum_bad_f32(b, X64_XMM1, X64_XMM5, X64_XMM3, X64_XMM4);
        emit_vmx_accum_bad_f32(b, X64_XMM2, X64_XMM5, X64_XMM3, X64_XMM4);
        x64_ptest_xx(b, X64_XMM5, X64_XMM5);
        if (st)
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
        else
            j_slow1 = x64_jcc_rel32(b, X64_CC_NZ);

        if (b->has_fma3) {
            if (low == 46) {
                x64_vfmadd213ps_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
            } else {
                x64_vfmsub213ps_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
                x64_pxor_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(sign32));
            }
            x64_pxor_xx(b, X64_XMM5, X64_XMM5);
            emit_vmx_accum_bad_f32(b, X64_XMM0, X64_XMM5, X64_XMM3, X64_XMM4);
            x64_ptest_xx(b, X64_XMM5, X64_XMM5);
            j_slow2 = x64_jcc_rel32(b, X64_CC_NZ);
            x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
        } else {
            x64_cvtps2pd_xx(b, X64_XMM3, X64_XMM0);
            x64_cvtps2pd_xx(b, X64_XMM4, X64_XMM2);
            x64_mulpd_xx(b, X64_XMM3, X64_XMM4);
            x64_cvtps2pd_xx(b, X64_XMM4, X64_XMM1);
            if (low == 46)
                x64_addpd_xx(b, X64_XMM3, X64_XMM4);
            else
                x64_subpd_xx(b, X64_XMM3, X64_XMM4);

            x64_movhlps_xx(b, X64_XMM0, X64_XMM0);
            x64_movhlps_xx(b, X64_XMM2, X64_XMM2);
            x64_movhlps_xx(b, X64_XMM1, X64_XMM1);
            x64_cvtps2pd_xx(b, X64_XMM0, X64_XMM0);
            x64_cvtps2pd_xx(b, X64_XMM2, X64_XMM2);
            x64_mulpd_xx(b, X64_XMM0, X64_XMM2);
            x64_cvtps2pd_xx(b, X64_XMM1, X64_XMM1);
            if (low == 46)
                x64_addpd_xx(b, X64_XMM0, X64_XMM1);
            else
                x64_subpd_xx(b, X64_XMM0, X64_XMM1);

            x64_movdqa_xx(b, X64_XMM4, X64_XMM3);
            x64_pand_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(fma_tie_mask));
            x64_pcmpeqq_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(fma_tie_val));
            x64_movdqa_xx(b, X64_XMM5, X64_XMM0);
            x64_pand_xm(b, X64_XMM5, X64_R12, VMX_CONST_OFF(fma_tie_mask));
            x64_pcmpeqq_xm(b, X64_XMM5, X64_R12, VMX_CONST_OFF(fma_tie_val));
            x64_por_xx(b, X64_XMM5, X64_XMM4);

            x64_cvtpd2ps_xx(b, X64_XMM3, X64_XMM3);
            x64_cvtpd2ps_xx(b, X64_XMM0, X64_XMM0);
            x64_movlhps_xx(b, X64_XMM3, X64_XMM0);
            if (low == 47)
                x64_pxor_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(sign32));

            emit_vmx_accum_bad_f32(b, X64_XMM3, X64_XMM5, X64_XMM1, X64_XMM2);
            x64_ptest_xx(b, X64_XMM5, X64_XMM5);
            st->has_jcc2 = 1;
            st->jcc2 = x64_jcc_rel32(b, X64_CC_NZ);
        }

        if (b->has_fma3) {
            /* Inf/NaN/denormal lanes: full vec_float semantics inline (NJ flush, default NaN 0x7fc00000, first NaN
             * input of a, b, c quieted). */
            size_t j_fast = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_slow1, b->p);
            x64_patch_rel32(b, j_slow2, b->p);
            x64_movdqa_xx(b, X64_XMM0, xa);
            x64_movdqa_xx(b, X64_XMM1, xb);
            x64_movdqa_xx(b, X64_XMM2, xc);
            x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
            x64_pshufb_xm(b, X64_XMM1, X64_R12, VMX_CONST_OFF(rev32));
            x64_pshufb_xm(b, X64_XMM2, X64_R12, VMX_CONST_OFF(rev32));
            x64_test_mi32(b, X64_RBP, CPU_OFF(vscr), 0x10000);
            size_t j_nj0 = x64_jcc_rel32(b, X64_CC_Z);
            vmx_flush_denorm_f32(b, X64_XMM0, X64_XMM3, X64_XMM4);
            vmx_flush_denorm_f32(b, X64_XMM1, X64_XMM3, X64_XMM4);
            vmx_flush_denorm_f32(b, X64_XMM2, X64_XMM3, X64_XMM4);
            x64_patch_rel32(b, j_nj0, b->p);
            x64_movdqa_xx(b, X64_XMM3, X64_XMM0);
            if (low == 46) {
                x64_vfmadd213ps_xxx(b, X64_XMM3, X64_XMM2, X64_XMM1);
            } else {
                x64_vfmsub213ps_xxx(b, X64_XMM3, X64_XMM2, X64_XMM1);
                x64_pxor_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(sign32));
            }
            x64_test_mi32(b, X64_RBP, CPU_OFF(vscr), 0x10000);
            size_t j_nj0b = x64_jcc_rel32(b, X64_CC_Z);
            vmx_flush_denorm_f32(b, X64_XMM3, X64_XMM4, X64_XMM5);
            x64_patch_rel32(b, j_nj0b, b->p);
            x64_movdqa_xx(b, X64_XMM4, X64_XMM3);
            x64_cmpps_xx(b, X64_XMM4, X64_XMM3, 3); /* unordered: NaN result */
            vmx_splat_eax(b, X64_XMM5, 0x7FC00000u);
            vmx_blend_mask(b, X64_XMM3, X64_XMM5, X64_XMM4);
            static const int nan_order[3] = {X64_XMM2, X64_XMM1, X64_XMM0}; /* lowest priority first */
            for (int i = 0; i < 3; i++) {
                int v = nan_order[i];
                x64_movdqa_xx(b, X64_XMM4, v);
                x64_pand_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(abs32_le));
                x64_pcmpgtd_xm(b, X64_XMM4, X64_R12, VMX_CONST_OFF(exp32_le));
                vmx_splat_eax(b, X64_XMM5, 0x00400000u);
                x64_por_xx(b, X64_XMM5, v);
                vmx_blend_mask(b, X64_XMM3, X64_XMM5, X64_XMM4);
            }
            x64_patch_rel32(b, j_fast, b->p);
        }
        x64_pshufb_xm(b, X64_XMM3, X64_R12, VMX_CONST_OFF(rev32));
        x64_movdqa_xx(b, xd, X64_XMM3);
        if (st)
            st->resume = b->p;
        ctx->insns++;
        return 0;
    }

    /* vsumsws (0x788): signed 32-bit sum across all 4 words of vA + word 3 of vB, saturate to s32 in word 3 */
    if (xo == 0x788u && b->has_ssse3) {
        int xa = vr_read(ctx, (int)a);
        int xb = vr_read(ctx, (int)breg);
        int xd = vr_write(ctx, (int)d);
        x64_movdqa_xx(b, X64_XMM0, xa);
        x64_pshufb_xm(b, X64_XMM0, X64_R12, VMX_CONST_OFF(rev32));
        x64_pshufd_xx(b, X64_XMM1, xb, 0xFF);
        x64_movd_rx(b, X64_RAX, X64_XMM1);
        x64_bswap32(b, X64_RAX);
        x64_movsxd_r64_r32(b, X64_RAX, X64_RAX);
        x64_movq_rx(b, X64_RDX, X64_XMM0);
        x64_movsxd_r64_r32(b, X64_RCX, X64_RDX);
        x64_add_rr64(b, X64_RAX, X64_RCX);
        x64_sar_ri64(b, X64_RDX, 32);
        x64_add_rr64(b, X64_RAX, X64_RDX);
        x64_pshufd_xx(b, X64_XMM0, X64_XMM0, 0xEE);
        x64_movq_rx(b, X64_RDX, X64_XMM0);
        x64_movsxd_r64_r32(b, X64_RCX, X64_RDX);
        x64_add_rr64(b, X64_RAX, X64_RCX);
        x64_sar_ri64(b, X64_RDX, 32);
        x64_add_rr64(b, X64_RAX, X64_RDX);
        x64_movsxd_r64_r32(b, X64_RCX, X64_RAX);
        x64_cmp_rr64(b, X64_RAX, X64_RCX);
        size_t j_nosat = x64_jcc_rel32(b, X64_CC_E);
        x64_or_mi32(b, X64_RBP, CPU_OFF(vscr), 1);
        x64_mov_ri32(b, X64_RCX, 0x7FFFFFFF);
        x64_mov_ri32(b, X64_RDX, (int32_t)0x80000000u);
        x64_test_rr64(b, X64_RAX, X64_RAX);
        x64_cmovcc_rr32(b, X64_CC_S, X64_RCX, X64_RDX);
        x64_mov_rr32(b, X64_RAX, X64_RCX);
        x64_patch_rel32(b, j_nosat, b->p);
        x64_bswap32(b, X64_RAX);
        x64_movd_xr(b, xd, X64_RAX);
        x64_pslldq_imm(b, xd, 12);
        ctx->insns++;
        return 0;
    }

    /* Inline VMX helper call for remaining valid opcode-4 instructions (mfvscr, mtvscr, vrefp, vsum*, etc.).
     * If ppc_altivec returns 0 (invalid opcode-4), fall out to interp_step at cur_pc. */
    if (!ctx->insns)
        return -1; /* Let illegal/edge first-instruction run via interp_step cleanly */
    X64Stub *st = add_stub(ctx, STUB_VMX_HELPER);
    if (!st)
        return -1;
    st->insn = in;
    st->jcc1 = x64_jmp_rel32(b);
    st->resume = b->p;
    ctx->insns++;
    return 0;
}

static int vmx_translate_op4(X64Ctx *ctx, uint32_t in) {
    uint8_t *saved_p = ctx->b.p;
    int saved_nstubs = ctx->nstubs;
    int saved_vc = ctx->vec_checked;
    if (emit_require_vec(ctx) < 0)
        return -1;
    int rc = vmx_translate_op4_body(ctx, in);
    if (rc < 0) {
        ctx->b.p = saved_p;
        ctx->nstubs = saved_nstubs;
        ctx->vec_checked = saved_vc;
    }
    return rc;
}

#endif /* PT_VMX_X86_64_H */