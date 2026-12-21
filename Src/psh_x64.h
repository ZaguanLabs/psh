/*
 * psh_x64.h - Shared x86-64 machine code emitter for psh JIT backends
 */

#ifndef PSH_X64_H
#define PSH_X64_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

enum {
    R_RAX = 0, R_RCX = 1, R_RDX = 2, R_RBX = 3,
    R_RSP = 4, R_RBP = 5, R_RSI = 6, R_RDI = 7,
    R_R8  = 8, R_R9  = 9, R_R10 = 10, R_R11 = 11,
    R_R12 = 12, R_R13 = 13, R_R14 = 14, R_R15 = 15
};

enum {
    CC_B  = 0x2, /* below (unsigned <) */
    CC_AE = 0x3, /* above or equal (unsigned >=) */
    CC_E  = 0x4, /* equal / zero */
    CC_NE = 0x5, /* not equal / not zero */
    CC_BE = 0x6, /* below or equal (unsigned <=) */
    CC_A  = 0x7, /* above (unsigned >) */
    CC_P  = 0xa, /* parity (NaN after ucomisd) */
    CC_NP = 0xb, /* not parity */
    CC_L  = 0xc, /* signed < */
    CC_GE = 0xd, /* signed >= */
    CC_LE = 0xe, /* signed <= */
    CC_G  = 0xf  /* signed > */
};

#define PSH_X64_BUF_CAP    32768
#define PSH_X64_MAX_FIXUPS 1024

struct psh_x64_fixup {
    uint32_t disp_off;
    int target_lbl;
};

struct psh_x64_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    int err;
    struct psh_x64_fixup fixups[PSH_X64_MAX_FIXUPS];
    unsigned nfixups;
};

static inline void
x_b1(struct psh_x64_buf *b, uint8_t v)
{
    if (b->len + 1 > b->cap) { b->err = 1; return; }
    b->data[b->len++] = v;
}

static inline void
x_b2(struct psh_x64_buf *b, uint8_t v0, uint8_t v1)
{
    if (b->len + 2 > b->cap) { b->err = 1; return; }
    b->data[b->len] = v0;
    b->data[b->len + 1] = v1;
    b->len += 2;
}

static inline void
x_b3(struct psh_x64_buf *b, uint8_t v0, uint8_t v1, uint8_t v2)
{
    if (b->len + 3 > b->cap) { b->err = 1; return; }
    b->data[b->len] = v0;
    b->data[b->len + 1] = v1;
    b->data[b->len + 2] = v2;
    b->len += 3;
}

static inline void
x_b4(struct psh_x64_buf *b, uint8_t v0, uint8_t v1, uint8_t v2, uint8_t v3)
{
    if (b->len + 4 > b->cap) { b->err = 1; return; }
    b->data[b->len] = v0;
    b->data[b->len + 1] = v1;
    b->data[b->len + 2] = v2;
    b->data[b->len + 3] = v3;
    b->len += 4;
}

static inline void
x_u32(struct psh_x64_buf *b, uint32_t v)
{
    if (b->len + 4 > b->cap) { b->err = 1; return; }
    memcpy(b->data + b->len, &v, 4);
    b->len += 4;
}

static inline void
x_u64(struct psh_x64_buf *b, uint64_t v)
{
    if (b->len + 8 > b->cap) { b->err = 1; return; }
    memcpy(b->data + b->len, &v, 8);
    b->len += 8;
}

static inline void
x_rex(struct psh_x64_buf *b, int w, int r, int x, int rb)
{
    uint8_t rex = (uint8_t)(0x40U | ((w ? 1U : 0U) << 3) |
			    (((unsigned)r >> 3) << 2) |
			    (((unsigned)x >> 3) << 1) |
			    ((unsigned)rb >> 3));
    if (rex != 0x40U)
	x_b1(b, rex);
}

static inline void
x_rex_w(struct psh_x64_buf *b, int r, int x, int rb)
{
    uint8_t rex = (uint8_t)(0x48U |
			    (((unsigned)r >> 3) << 2) |
			    (((unsigned)x >> 3) << 1) |
			    ((unsigned)rb >> 3));
    x_b1(b, rex);
}

static inline void
x_modrm_rr(struct psh_x64_buf *b, int reg, int rm)
{
    x_b1(b, (uint8_t)(0xc0U | (((unsigned)reg & 7U) << 3) | ((unsigned)rm & 7U)));
}

static inline void
x_modrm_mem(struct psh_x64_buf *b, int reg, int base, int32_t disp)
{
    unsigned r = (unsigned)reg & 7U;
    unsigned bm = (unsigned)base & 7U;
    if (disp == 0 && bm != 5U) {
	x_b1(b, (uint8_t)((r << 3) | bm));
	if (bm == 4U)
	    x_b1(b, 0x24);
    } else if (disp >= -128 && disp <= 127) {
	x_b1(b, (uint8_t)(0x40U | (r << 3) | bm));
	if (bm == 4U)
	    x_b1(b, 0x24);
	x_b1(b, (uint8_t)(int8_t)disp);
    } else {
	x_b1(b, (uint8_t)(0x80U | (r << 3) | bm));
	if (bm == 4U)
	    x_b1(b, 0x24);
	x_u32(b, (uint32_t)disp);
    }
}

static inline void
x_modrm_sib(struct psh_x64_buf *b, int reg, int base, int index,
	    unsigned scale_bits, int32_t disp)
{
    unsigned r = (unsigned)reg & 7U;
    unsigned bm = (unsigned)base & 7U;
    unsigned im = (unsigned)index & 7U;
    uint8_t sib = (uint8_t)((scale_bits << 6) | (im << 3) | bm);
    if (disp == 0 && bm != 5U) {
	x_b2(b, (uint8_t)((r << 3) | 4U), sib);
    } else if (disp >= -128 && disp <= 127) {
	x_b3(b, (uint8_t)(0x40U | (r << 3) | 4U), sib, (uint8_t)(int8_t)disp);
    } else {
	x_b2(b, (uint8_t)(0x80U | (r << 3) | 4U), sib);
	x_u32(b, (uint32_t)disp);
    }
}

static inline int
x_fits_i32(int64_t v)
{
    return v >= (int64_t)INT32_MIN && v <= (int64_t)INT32_MAX;
}

static inline void x_endbr64(struct psh_x64_buf *b) { x_b4(b, 0xf3, 0x0f, 0x1e, 0xfa); }
static inline void x_ret(struct psh_x64_buf *b)     { x_b1(b, 0xc3); }
static inline void x_cqo(struct psh_x64_buf *b)     { x_b2(b, 0x48, 0x99); }

static inline void
x_push(struct psh_x64_buf *b, int r)
{
    if (r >= 8) x_b1(b, 0x41);
    x_b1(b, (uint8_t)(0x50 + (r & 7)));
}

static inline void
x_pop(struct psh_x64_buf *b, int r)
{
    if (r >= 8) x_b1(b, 0x41);
    x_b1(b, (uint8_t)(0x58 + (r & 7)));
}

static inline void
x_mov_rr(struct psh_x64_buf *b, int dst, int src)
{
    if (dst == src) return;
    x_rex_w(b, src, 0, dst);
    x_b1(b, 0x89);
    x_modrm_rr(b, src, dst);
}

static inline void
x_mov_ri(struct psh_x64_buf *b, int dst, int64_t imm)
{
    if (imm == 0) {
	x_rex(b, 0, dst, 0, dst);
	x_b1(b, 0x31);
	x_modrm_rr(b, dst, dst);
    } else if (imm > 0 && imm <= (int64_t)UINT32_MAX) {
	if (dst >= 8) x_b1(b, 0x41);
	x_b1(b, (uint8_t)(0xb8 + (dst & 7)));
	x_u32(b, (uint32_t)imm);
    } else if (x_fits_i32(imm)) {
	x_rex_w(b, 0, 0, dst);
	x_b1(b, 0xc7);
	x_modrm_rr(b, 0, dst);
	x_u32(b, (uint32_t)(int32_t)imm);
    } else {
	x_rex_w(b, 0, 0, dst);
	x_b1(b, (uint8_t)(0xb8 + (dst & 7)));
	x_u64(b, (uint64_t)imm);
    }
}

static inline void
x_mov_rm(struct psh_x64_buf *b, int dst, int base, int32_t disp)
{
    x_rex_w(b, dst, 0, base);
    x_b1(b, 0x8b);
    x_modrm_mem(b, dst, base, disp);
}

static inline void
x_mov_mr(struct psh_x64_buf *b, int base, int32_t disp, int src)
{
    x_rex_w(b, src, 0, base);
    x_b1(b, 0x89);
    x_modrm_mem(b, src, base, disp);
}

static inline void
x_mov32_rm(struct psh_x64_buf *b, int dst, int base, int32_t disp)
{
    x_rex(b, 0, dst, 0, base);
    x_b1(b, 0x8b);
    x_modrm_mem(b, dst, base, disp);
}

static inline void
x_mov32_mr(struct psh_x64_buf *b, int base, int32_t disp, int src)
{
    x_rex(b, 0, src, 0, base);
    x_b1(b, 0x89);
    x_modrm_mem(b, src, base, disp);
}

static inline void
x_mov32_mi(struct psh_x64_buf *b, int base, int32_t disp, int32_t imm)
{
    x_rex(b, 0, 0, 0, base);
    x_b1(b, 0xc7);
    x_modrm_mem(b, 0, base, disp);
    x_u32(b, (uint32_t)imm);
}

static inline void
x_movzx_rm8(struct psh_x64_buf *b, int dst, int base, int32_t disp)
{
    x_rex(b, 0, dst, 0, base);
    x_b2(b, 0x0f, 0xb6);
    x_modrm_mem(b, dst, base, disp);
}

static inline void
x_movzx_rm8_sib(struct psh_x64_buf *b, int dst, int base, int index)
{
    x_rex(b, 0, dst, index, base);
    x_b2(b, 0x0f, 0xb6);
    x_modrm_sib(b, dst, base, index, 0, 0);
}

static inline void
x_mov8_mi_sib(struct psh_x64_buf *b, int base, int index, uint8_t imm)
{
    x_rex(b, 0, 0, index, base);
    x_b1(b, 0xc6);
    x_modrm_sib(b, 0, base, index, 0, 0);
    x_b1(b, imm);
}

static inline void
x_mov8_mr_sib(struct psh_x64_buf *b, int base, int index, int src)
{
    if (src >= 4 || base >= 8 || index >= 8)
	x_b1(b, (uint8_t)(0x40U | (((unsigned)src >> 3) << 2) |
			  (((unsigned)index >> 3) << 1) | ((unsigned)base >> 3)));
    x_b1(b, 0x88);
    x_modrm_sib(b, src, base, index, 0, 0);
}

static inline void
x_mov8_mi_sib_disp(struct psh_x64_buf *b, int base, int index, int32_t disp, uint8_t imm)
{
    x_rex(b, 0, 0, index, base);
    x_b1(b, 0xc6);
    x_modrm_sib(b, 0, base, index, 0, disp);
    x_b1(b, imm);
}

static inline void
x_lea_rm(struct psh_x64_buf *b, int dst, int base, int32_t disp)
{
    x_rex_w(b, dst, 0, base);
    x_b1(b, 0x8d);
    x_modrm_mem(b, dst, base, disp);
}

static inline void
x_alu_rr(struct psh_x64_buf *b, uint8_t op, int dst, int src)
{
    x_rex_w(b, src, 0, dst);
    x_b1(b, op);
    x_modrm_rr(b, src, dst);
}

static inline void
x_alu_ri(struct psh_x64_buf *b, int ext, int dst, int32_t imm)
{
    x_rex_w(b, 0, 0, dst);
    if (imm >= -128 && imm <= 127) {
	x_b1(b, 0x83);
	x_modrm_rr(b, ext, dst);
	x_b1(b, (uint8_t)(int8_t)imm);
    } else {
	x_b1(b, 0x81);
	x_modrm_rr(b, ext, dst);
	x_u32(b, (uint32_t)imm);
    }
}

static inline void
x_alu_mi32(struct psh_x64_buf *b, int ext, int base, int32_t disp, int32_t imm)
{
    x_rex_w(b, 0, 0, base);
    if (imm >= -128 && imm <= 127) {
	x_b1(b, 0x83);
	x_modrm_mem(b, ext, base, disp);
	x_b1(b, (uint8_t)(int8_t)imm);
    } else {
	x_b1(b, 0x81);
	x_modrm_mem(b, ext, base, disp);
	x_u32(b, (uint32_t)imm);
    }
}

static inline void
x_sub32_mi(struct psh_x64_buf *b, int base, int32_t disp, int8_t imm)
{
    x_rex(b, 0, 0, 0, base);
    x_b1(b, 0x83);
    x_modrm_mem(b, 5, base, disp);
    x_b1(b, (uint8_t)imm);
}

static inline void
x_cmp32_mi(struct psh_x64_buf *b, int base, int32_t disp, int8_t imm)
{
    x_rex(b, 0, 0, 0, base);
    x_b1(b, 0x83);
    x_modrm_mem(b, 7, base, disp);
    x_b1(b, (uint8_t)imm);
}

static inline void
x_test_rr(struct psh_x64_buf *b, int a, int c)
{
    x_rex_w(b, c, 0, a);
    x_b1(b, 0x85);
    x_modrm_rr(b, c, a);
}

static inline void
x_test_ri(struct psh_x64_buf *b, int r, int32_t imm)
{
    x_rex_w(b, 0, 0, r);
    x_b1(b, 0xf7);
    x_modrm_rr(b, 0, r);
    x_u32(b, (uint32_t)imm);
}

static inline void
x_bt_rr(struct psh_x64_buf *b, int base_r, int bit_r)
{
    /* bt r64, r64: 48 0F A3 /r -> CF = bit(base_r, bit_r & 63) */
    x_rex_w(b, bit_r, 0, base_r);
    x_b2(b, 0x0f, 0xa3);
    x_modrm_rr(b, bit_r, base_r);
}

static inline void
x_imul_rr(struct psh_x64_buf *b, int dst, int src)
{
    x_rex_w(b, dst, 0, src);
    x_b2(b, 0x0f, 0xaf);
    x_modrm_rr(b, dst, src);
}

static inline void
x_imul_rri(struct psh_x64_buf *b, int dst, int src, int32_t imm)
{
    x_rex_w(b, dst, 0, src);
    if (imm >= -128 && imm <= 127) {
	x_b1(b, 0x6b);
	x_modrm_rr(b, dst, src);
	x_b1(b, (uint8_t)(int8_t)imm);
    } else {
	x_b1(b, 0x69);
	x_modrm_rr(b, dst, src);
	x_u32(b, (uint32_t)imm);
    }
}

static inline void
x_idiv_r(struct psh_x64_buf *b, int r)
{
    x_rex_w(b, 0, 0, r);
    x_b1(b, 0xf7);
    x_modrm_rr(b, 7, r);
}

static inline void
x_neg_r(struct psh_x64_buf *b, int r)
{
    x_rex_w(b, 0, 0, r);
    x_b1(b, 0xf7);
    x_modrm_rr(b, 3, r);
}

static inline void
x_not_r(struct psh_x64_buf *b, int r)
{
    x_rex_w(b, 0, 0, r);
    x_b1(b, 0xf7);
    x_modrm_rr(b, 2, r);
}

static inline void
x_shift_cl(struct psh_x64_buf *b, int ext, int r)
{
    x_rex_w(b, 0, 0, r);
    x_b1(b, 0xd3);
    x_modrm_rr(b, ext, r);
}

static inline void
x_shift_imm(struct psh_x64_buf *b, int ext, int r, uint8_t imm)
{
    x_rex_w(b, 0, 0, r);
    x_b1(b, 0xc1);
    x_modrm_rr(b, ext, r);
    x_b1(b, imm & 63U);
}

static inline void
x_setcc_zx(struct psh_x64_buf *b, int cc, int dst)
{
    if (dst >= 4)
	x_b1(b, (uint8_t)(0x40U | ((unsigned)dst >> 3)));
    x_b2(b, 0x0f, (uint8_t)(0x90 + cc));
    x_modrm_rr(b, 0, dst);
    x_rex(b, 0, dst, 0, dst);
    if (dst >= 4 && dst < 8)
	x_b1(b, 0x40);
    x_b2(b, 0x0f, 0xb6);
    x_modrm_rr(b, dst, dst);
}

static inline void
x_call_abs(struct psh_x64_buf *b, void *fn)
{
    x_mov_ri(b, R_RAX, (int64_t)(uintptr_t)fn);
    x_b2(b, 0xff, 0xd0);
}

static inline void
x_jmp_lbl(struct psh_x64_buf *b, int lbl)
{
    if (b->nfixups >= PSH_X64_MAX_FIXUPS) { b->err = 1; return; }
    x_b1(b, 0xe9);
    b->fixups[b->nfixups].disp_off = (uint32_t)b->len;
    b->fixups[b->nfixups].target_lbl = lbl;
    b->nfixups++;
    x_u32(b, 0);
}

static inline void
x_jcc_lbl(struct psh_x64_buf *b, int cc, int lbl)
{
    if (b->nfixups >= PSH_X64_MAX_FIXUPS) { b->err = 1; return; }
    x_b2(b, 0x0f, (uint8_t)(0x80 + cc));
    b->fixups[b->nfixups].disp_off = (uint32_t)b->len;
    b->fixups[b->nfixups].target_lbl = lbl;
    b->nfixups++;
    x_u32(b, 0);
}

static inline size_t
x_jcc_rel8(struct psh_x64_buf *b, int cc)
{
    x_b2(b, (uint8_t)(0x70 + cc), 0);
    return b->len - 1;
}

static inline size_t
x_jmp_rel8(struct psh_x64_buf *b)
{
    x_b2(b, 0xeb, 0);
    return b->len - 1;
}

static inline void
x_patch_rel8(struct psh_x64_buf *b, size_t off)
{
    intptr_t delta = (intptr_t)b->len - (intptr_t)(off + 1);
    if (delta < -128 || delta > 127) { b->err = 1; return; }
    b->data[off] = (uint8_t)(int8_t)delta;
}

static inline size_t
x_jcc_rel32(struct psh_x64_buf *b, int cc)
{
    x_b2(b, 0x0f, (uint8_t)(0x80 + cc));
    x_u32(b, 0);
    return b->len - 4;
}

static inline size_t
x_jmp_rel32(struct psh_x64_buf *b)
{
    x_b1(b, 0xe9);
    x_u32(b, 0);
    return b->len - 4;
}

static inline void
x_patch_rel32(struct psh_x64_buf *b, size_t off)
{
    int32_t delta = (int32_t)((intptr_t)b->len - (intptr_t)(off + 4));
    memcpy(b->data + off, &delta, 4);
}

static inline int
x_resolve_fixups(struct psh_x64_buf *b, const int32_t *lbl_off, unsigned nlbls)
{
    unsigned i;
    for (i = 0; i < b->nfixups; i++) {
	int lbl = b->fixups[i].target_lbl;
	uint32_t off = b->fixups[i].disp_off;
	int32_t rel;
	if (lbl < 0 || (unsigned)lbl >= nlbls || lbl_off[lbl] < 0)
	    return 0;
	rel = lbl_off[lbl] - (int32_t)(off + 4);
	memcpy(b->data + off, &rel, 4);
    }
    return 1;
}

/* SSE2 helpers (XMM0..XMM7) */
static inline void
x_movsd_xm(struct psh_x64_buf *b, int xmm, int base, int32_t disp)
{
    x_b1(b, 0xf2);
    x_rex(b, 0, xmm, 0, base);
    x_b2(b, 0x0f, 0x10);
    x_modrm_mem(b, xmm, base, disp);
}

static inline void
x_movsd_mx(struct psh_x64_buf *b, int base, int32_t disp, int xmm)
{
    x_b1(b, 0xf2);
    x_rex(b, 0, xmm, 0, base);
    x_b2(b, 0x0f, 0x11);
    x_modrm_mem(b, xmm, base, disp);
}

static inline void
x_sse_op_xx(struct psh_x64_buf *b, uint8_t op, int dst, int src)
{
    x_b1(b, 0xf2);
    x_rex(b, 0, dst, 0, src);
    x_b2(b, 0x0f, op);
    x_modrm_rr(b, dst, src);
}

static inline void
x_xorpd_xx(struct psh_x64_buf *b, int dst, int src)
{
    x_b1(b, 0x66);
    x_rex(b, 0, dst, 0, src);
    x_b2(b, 0x0f, 0x57);
    x_modrm_rr(b, dst, src);
}

static inline void
x_andpd_xx(struct psh_x64_buf *b, int dst, int src)
{
    x_b1(b, 0x66);
    x_rex(b, 0, dst, 0, src);
    x_b2(b, 0x0f, 0x54);
    x_modrm_rr(b, dst, src);
}

static inline void
x_ucomisd_xx(struct psh_x64_buf *b, int a, int c)
{
    x_b1(b, 0x66);
    x_rex(b, 0, a, 0, c);
    x_b2(b, 0x0f, 0x2e);
    x_modrm_rr(b, a, c);
}

static inline void
x_cvtsi2sd_xr(struct psh_x64_buf *b, int xmm, int gpr)
{
    x_b1(b, 0xf2);
    x_rex_w(b, xmm, 0, gpr);
    x_b2(b, 0x0f, 0x2a);
    x_modrm_rr(b, xmm, gpr);
}

static inline void
x_cvttsd2si_rx(struct psh_x64_buf *b, int gpr, int xmm)
{
    x_b1(b, 0xf2);
    x_rex_w(b, gpr, 0, xmm);
    x_b2(b, 0x0f, 0x2c);
    x_modrm_rr(b, gpr, xmm);
}

static inline void
x_movq_xr(struct psh_x64_buf *b, int xmm, int gpr)
{
    x_b1(b, 0x66);
    x_rex_w(b, xmm, 0, gpr);
    x_b2(b, 0x0f, 0x6e);
    x_modrm_rr(b, xmm, gpr);
}

#endif /* PSH_X64_H */
