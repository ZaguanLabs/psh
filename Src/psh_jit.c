/*
 * psh_jit.c - Native x86-64 W^X JIT compiler for psh
 *
 * Compiles hot Phase E2 LVM loops (pure integer, mixed int/float, shadow
 * numeric arrays, C mathfuncs) directly to x86-64 machine code.
 *
 * Security & compatibility properties:
 *  - Strictly W^X: pages are never mapped PROT_WRITE|PROT_EXEC simultaneously.
 *  - CET/IBT compliant: all indirect entry points begin with `endbr64`.
 *  - Strictly libc-only (mmap/mprotect/munmap/getenv); no libm or LLVM deps.
 *  - Zero memory overhead until first JIT compilation (lazy arena allocation).
 *  - Runtime kill switch: PSH_NO_JIT=1 disables JIT compilation cleanly.
 *  - Graceful fallback: if mmap/mprotect(PROT_EXEC) fails, disables JIT and
 *    falls back transparently to the Phase E2 LVM / interpreter.
 */

#include "zsh.mdh"
#include "psh_jit.h"
#include "psh_x64.h"
#include "psh_jit.pro"

#if PSH_HAVE_X64_JIT

#include <sys/mman.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Verify mnumber layout assumptions at compile time */
#define MNUM_OFF_U    0
#define MNUM_OFF_TYPE 8
typedef char psh_jit_chk_mnum_size[(sizeof(mnumber) == 16) ? 1 : -1];
typedef char psh_jit_chk_mnum_u[(offsetof(mnumber, u) == MNUM_OFF_U) ? 1 : -1];
typedef char psh_jit_chk_mnum_type[(offsetof(mnumber, type) == MNUM_OFF_TYPE) ? 1 : -1];

/* =========================================================================
 * W^X Executable Code Arena
 * ========================================================================= */

#define PSH_JIT_CHUNK_SIZE  (64U * 1024U)
#define PSH_JIT_MAX_CHUNKS  64U /* 4 MiB hard cap */

struct psh_jit_chunk {
    uint8_t *base;
    size_t size;
    size_t used;
    int is_rx;
};

static struct psh_jit_chunk psh_jit_chunks[PSH_JIT_MAX_CHUNKS];
static unsigned psh_jit_nchunks;
static int psh_jit_env_checked;
static int psh_jit_disabled;

static inline int
psh_jit_is_enabled(void)
{
    if (!psh_jit_env_checked) {
	const char *env = getenv("PSH_NO_JIT");
	psh_jit_env_checked = 1;
	if (env && env[0] && !(env[0] == '0' && env[1] == '\0'))
	    psh_jit_disabled = 1;
    }
    return !psh_jit_disabled;
}

static void *
psh_jit_publish(const uint8_t *code, size_t len)
{
    size_t aligned = (len + 15U) & ~(size_t)15U;
    struct psh_jit_chunk *ch = NULL;
    uint8_t *dst;

    if (!psh_jit_is_enabled() || aligned == 0 || aligned > PSH_JIT_CHUNK_SIZE)
	return NULL;

    queue_signals();
    if (psh_jit_nchunks > 0) {
	struct psh_jit_chunk *last = &psh_jit_chunks[psh_jit_nchunks - 1];
	if (last->used + aligned <= last->size)
	    ch = last;
    }
    if (!ch) {
	void *mem;
	if (psh_jit_nchunks >= PSH_JIT_MAX_CHUNKS) {
	    unqueue_signals();
	    return NULL;
	}
	mem = mmap(NULL, PSH_JIT_CHUNK_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) {
	    psh_jit_disabled = 1;
	    unqueue_signals();
	    return NULL;
	}
	ch = &psh_jit_chunks[psh_jit_nchunks++];
	ch->base = (uint8_t *)mem;
	ch->size = PSH_JIT_CHUNK_SIZE;
	ch->used = 0;
	ch->is_rx = 0;
    }

    if (ch->is_rx) {
	if (mprotect(ch->base, ch->size, PROT_READ | PROT_WRITE) != 0) {
	    psh_jit_disabled = 1;
	    unqueue_signals();
	    return NULL;
	}
	ch->is_rx = 0;
    }

    dst = ch->base + ch->used;
    memcpy(dst, code, len);
    if (aligned > len)
	memset(dst + len, 0xcc, aligned - len);
    ch->used += aligned;

    if (mprotect(ch->base, ch->size, PROT_READ | PROT_EXEC) != 0) {
	ch->used -= aligned;
	psh_jit_disabled = 1;
	unqueue_signals();
	return NULL;
    }
    ch->is_rx = 1;
    unqueue_signals();
    return (void *)dst;
}

int
psh_jit_is_enabled_ext(void)
{
    return psh_jit_is_enabled();
}

void *
psh_jit_publish_code(const unsigned char *code, size_t len)
{
    return psh_jit_publish(code, len);
}

/* =========================================================================
 * Runtime Helpers Called from JIT Code
 * ========================================================================= */

static int
psh_jit_poll_interrupt(void)
{
    return (errflag || breaks || retflag) ? 1 : 0;
}

static int
psh_jit_int_pow_helper(zlong base, zlong exp, zlong *out)
{
    zulong res = 1, b = (zulong)base;
    if (exp < 0 || exp > 62)
	return 0;
    while (exp > 0) {
	if (exp & 1)
	    res *= b;
	exp >>= 1;
	if (exp)
	    b *= b;
    }
    *out = (zlong)res;
    return 1;
}

static int
psh_jit_to_zlong_safe(mnumber v, zlong *out)
{
    if (v.type == MN_INTEGER) {
	*out = v.u.l;
	return 1;
    }
    if (v.u.d >= -9223372036854775808.0 && v.u.d < 9223372036854775808.0) {
	*out = (zlong)v.u.d;
	return 1;
    }
    return 0;
}

static void
psh_jit_mixed_flush_scalars(struct psh_jit_mixed_ctx *ctx)
{
    unsigned i;
    for (i = 0; i < ctx->nvars; i++) {
	if ((ctx->write_mask & (1U << i)) && !(ctx->arr_mask & (1U << i))) {
	    if (ctx->vkind[i] == 1)
		ctx->pms[i]->u.val = ctx->regs[i].u.l;
	    else
		ctx->pms[i]->u.dval = ctx->regs[i].u.d;
	}
    }
}

static void
psh_jit_mixed_reload_scalars(struct psh_jit_mixed_ctx *ctx)
{
    unsigned i;
    for (i = 0; i < ctx->nvars; i++) {
	if ((ctx->write_mask & (1U << i)) && !(ctx->arr_mask & (1U << i))) {
	    if (ctx->vkind[i] == 1)
		ctx->regs[i].u.l = ctx->pms[i]->u.val;
	    else
		ctx->regs[i].u.d = ctx->pms[i]->u.dval;
	} else if (ctx->arr_mask & (1U << i)) {
	    (void)psh_num_arr_acquire(ctx->pms[i], &ctx->arr_views[i]);
	}
    }
}

static int
psh_jit_mixed_load_arr_slow(struct psh_jit_mixed_ctx *ctx, unsigned vid,
			    const mnumber *idx_mn, mnumber *out)
{
    struct psh_num_arr_view *av = &ctx->arr_views[vid];
    zlong idx;
    if (!psh_jit_to_zlong_safe(*idx_mn, &idx))
	return PSH_JIT_RET_INT_EXP;
    if (idx < 0)
	idx = (zlong)av->len + 1 + idx;
    if (idx >= 1 && (size_t)idx <= av->len) {
	size_t pos = (size_t)(idx - 1);
	unsigned char tag = av->tags[pos];
	if (tag == 1 || tag == 2) {
	    *out = av->vals[pos];
	    return PSH_JIT_RET_OK;
	}
	if (tag == 0 && psh_num_arr_fill_elem(av, pos, out))
	    return PSH_JIT_RET_OK;
	{
	    unsigned ri;
	    mnumber mv;
	    psh_jit_mixed_flush_scalars(ctx);
	    for (ri = 0; ri < ctx->nvars; ri++)
		if ((ctx->arr_mask & (1U << ri)) && (ctx->write_mask & (1U << ri)))
		    psh_num_arr_flush(ctx->arr_views[ri].pm);
	    pushheap();
	    mv = matheval(dupstring(av->arr[pos]));
	    popheap();
	    if (errflag)
		return PSH_JIT_RET_ERRFLAG;
	    psh_jit_mixed_reload_scalars(ctx);
	    *out = mv;
	    return PSH_JIT_RET_OK;
	}
    }
    out->type = MN_INTEGER;
    out->u.l = 0;
    return PSH_JIT_RET_OK;
}

static int
psh_jit_mixed_store_arr_slow(struct psh_jit_mixed_ctx *ctx, unsigned vid,
			     const mnumber *idx_mn, const mnumber *val)
{
    struct psh_num_arr_view *av = &ctx->arr_views[vid];
    zlong idx;
    if (!psh_jit_to_zlong_safe(*idx_mn, &idx))
	return PSH_JIT_RET_INT_EXP;
    if (idx < 0)
	idx = (zlong)av->len + 1 + idx;
    if (idx >= 1 && (size_t)idx <= av->len) {
	size_t pos = (size_t)(idx - 1);
	av->vals[pos] = *val;
	av->tags[pos] = 2;
	if (pos < *av->dirty_lo) *av->dirty_lo = pos;
	if (pos + 1 > *av->dirty_hi) *av->dirty_hi = pos + 1;
	return PSH_JIT_RET_OK;
    }
    if (idx > 0 && psh_num_arr_write(av->pm, idx, *val, NULL, NULL, NULL) &&
	psh_num_arr_acquire(av->pm, av))
	return PSH_JIT_RET_OK;
    ctx->err_name = av->pm->node.nam;
    return PSH_JIT_RET_BAD_SUB;
}

static int
psh_jit_mixed_arr_rmw(struct psh_jit_mixed_ctx *ctx, unsigned op, unsigned vid,
		      const mnumber *idx_mn, const mnumber *rhs_in, mnumber *out)
{
    struct psh_num_arr_view *av = &ctx->arr_views[vid];
    zlong idx;
    mnumber cur, res;
    int rc;

    if (!psh_jit_to_zlong_safe(*idx_mn, &idx))
	return PSH_JIT_RET_INT_EXP;
    if (idx < 0)
	idx = (zlong)av->len + 1 + idx;
    if (idx <= 0) {
	ctx->err_name = av->pm->node.nam;
	return PSH_JIT_RET_BAD_SUB;
    }
    if ((size_t)idx <= av->len) {
	size_t pos = (size_t)(idx - 1);
	unsigned char tag = av->tags[pos];
	if (tag == 1 || tag == 2) {
	    cur = av->vals[pos];
	} else if (tag == 0 && psh_num_arr_fill_elem(av, pos, &cur)) {
	    /* cached */
	} else {
	    rc = psh_jit_mixed_load_arr_slow(ctx, vid, idx_mn, &cur);
	    if (rc != PSH_JIT_RET_OK)
		return rc;
	}
    } else {
	cur.type = MN_INTEGER;
	cur.u.l = 0;
    }

    if (op >= MBC_PREINC_ARR && op <= MBC_POSTDEC_ARR) {
	int is_inc = (op == MBC_PREINC_ARR || op == MBC_POSTINC_ARR);
	res = cur;
	if (res.type == MN_INTEGER)
	    res.u.l = is_inc ? (zlong)((zulong)res.u.l + 1U)
			     : (zlong)((zulong)res.u.l - 1U);
	else
	    res.u.d = is_inc ? (res.u.d + 1.0) : (res.u.d - 1.0);
	*out = (op == MBC_PREINC_ARR || op == MBC_PREDEC_ARR) ? res : cur;
    } else {
	mnumber rhs = *rhs_in;
	if (cur.type == MN_INTEGER && rhs.type == MN_INTEGER) {
	    res.type = MN_INTEGER;
	    if (op == MBC_C_ADD_ARR)
		res.u.l = (zlong)((zulong)cur.u.l + (zulong)rhs.u.l);
	    else if (op == MBC_C_SUB_ARR)
		res.u.l = (zlong)((zulong)cur.u.l - (zulong)rhs.u.l);
	    else if (op == MBC_C_MUL_ARR)
		res.u.l = (zlong)((zulong)cur.u.l * (zulong)rhs.u.l);
	    else if (op == MBC_C_DIV_ARR) {
		if (rhs.u.l == 0) return PSH_JIT_RET_DIVZERO;
		res.u.l = (rhs.u.l == -1) ? (zlong)(-(zulong)cur.u.l)
					  : (cur.u.l / rhs.u.l);
	    } else {
		if (rhs.u.l == 0) return PSH_JIT_RET_DIVZERO;
		res.u.l = (rhs.u.l == -1) ? 0 : (cur.u.l % rhs.u.l);
	    }
	} else {
	    double da = (cur.type == MN_INTEGER) ? (double)cur.u.l : cur.u.d;
	    double db = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
	    res.type = MN_FLOAT;
	    if (op == MBC_C_ADD_ARR) res.u.d = da + db;
	    else if (op == MBC_C_SUB_ARR) res.u.d = da - db;
	    else if (op == MBC_C_MUL_ARR) res.u.d = da * db;
	    else if (op == MBC_C_DIV_ARR) {
		if (db == 0.0) return PSH_JIT_RET_DIVZERO;
		res.u.d = da / db;
	    } else {
		if (db == 0.0) return PSH_JIT_RET_DIVZERO;
		res.u.d = psh_math_fmod(da, db);
	    }
	}
	*out = res;
    }

    if ((size_t)idx <= av->len) {
	size_t pos = (size_t)(idx - 1);
	av->vals[pos] = res;
	av->tags[pos] = 2;
	if (pos < *av->dirty_lo) *av->dirty_lo = pos;
	if (pos + 1 > *av->dirty_hi) *av->dirty_hi = pos + 1;
	return PSH_JIT_RET_OK;
    }
    if (psh_num_arr_write(av->pm, idx, res, NULL, NULL, NULL) &&
	psh_num_arr_acquire(av->pm, av))
	return PSH_JIT_RET_OK;
    ctx->err_name = av->pm->node.nam;
    return PSH_JIT_RET_BAD_SUB;
}

static int
psh_jit_mixed_call_func(struct psh_jit_mixed_ctx *ctx, unsigned fid, int argc,
			mnumber *args, mnumber *out)
{
    MathFunc f = ctx->funcs[fid];
    const char *fname = ctx->var_buf + ctx->var_off[fid];
    mnumber res = f->nfunc((char *)fname, argc, args, f->funcid);
    if (errflag)
	return PSH_JIT_RET_ERRFLAG;
    *out = res;
    return PSH_JIT_RET_OK;
}

static int
psh_jit_mixed_binop(unsigned op, const mnumber *a, const mnumber *b, mnumber *out)
{
    if (op == MBC_POWER) {
	if (a->type == MN_INTEGER && b->type == MN_INTEGER &&
	    b->u.l >= 0 && b->u.l <= 62) {
	    zlong r;
	    psh_jit_int_pow_helper(a->u.l, b->u.l, &r);
	    out->type = MN_INTEGER;
	    out->u.l = r;
	    return PSH_JIT_RET_OK;
	}
	{
	    double da = (a->type == MN_INTEGER) ? (double)a->u.l : a->u.d;
	    double db = (b->type == MN_INTEGER) ? (double)b->u.l : b->u.d;
	    if (db <= 0.0 && da == 0.0)
		return PSH_JIT_RET_DIVZERO;
	    if (da < 0.0 && (double)(zlong)db != db)
		return PSH_JIT_RET_IMAG_POW;
	    out->type = MN_FLOAT;
	    out->u.d = (db == 2.0) ? (da * da) : psh_math_pow(da, db);
	    return PSH_JIT_RET_OK;
	}
    }
    if (op == MBC_AND || op == MBC_XOR || op == MBC_OR ||
	op == MBC_SHL || op == MBC_SHR) {
	zlong ia, ib;
	if (!psh_jit_to_zlong_safe(*a, &ia) || !psh_jit_to_zlong_safe(*b, &ib))
	    return PSH_JIT_RET_INT_EXP;
	out->type = MN_INTEGER;
	if (op == MBC_AND) out->u.l = ia & ib;
	else if (op == MBC_XOR) out->u.l = ia ^ ib;
	else if (op == MBC_OR) out->u.l = ia | ib;
	else if (op == MBC_SHL) out->u.l = ia << ib;
	else out->u.l = ia >> ib;
	return PSH_JIT_RET_OK;
    }
    if (op == MBC_DXOR) {
	int ta, tb;
	if (a->type == MN_INTEGER) ta = (a->u.l != 0);
	else if (a->u.d > -2147483648.0 && a->u.d < 2147483648.0) ta = ((zlong)a->u.d != 0);
	else return PSH_JIT_RET_INT_EXP;
	if (b->type == MN_INTEGER) tb = (b->u.l != 0);
	else if (b->u.d > -2147483648.0 && b->u.d < 2147483648.0) tb = ((zlong)b->u.d != 0);
	else return PSH_JIT_RET_INT_EXP;
	out->type = MN_INTEGER;
	out->u.l = (ta != tb);
	return PSH_JIT_RET_OK;
    }
    if (op >= MBC_LES && op <= MBC_NEQ) {
	int r;
	if (a->type == MN_INTEGER && b->type == MN_INTEGER) {
	    if (op == MBC_LES) r = (a->u.l < b->u.l);
	    else if (op == MBC_LEQ) r = (a->u.l <= b->u.l);
	    else if (op == MBC_GRE) r = (a->u.l > b->u.l);
	    else if (op == MBC_GEQ) r = (a->u.l >= b->u.l);
	    else if (op == MBC_DEQ) r = (a->u.l == b->u.l);
	    else r = (a->u.l != b->u.l);
	} else {
	    double da = (a->type == MN_INTEGER) ? (double)a->u.l : a->u.d;
	    double db = (b->type == MN_INTEGER) ? (double)b->u.l : b->u.d;
	    if (op == MBC_LES) r = (da < db);
	    else if (op == MBC_LEQ) r = (da <= db);
	    else if (op == MBC_GRE) r = (da > db);
	    else if (op == MBC_GEQ) r = (da >= db);
	    else if (op == MBC_DEQ) r = (da == db);
	    else r = (da != db);
	}
	out->type = MN_INTEGER;
	out->u.l = r;
	return PSH_JIT_RET_OK;
    }
    if (a->type == MN_INTEGER && b->type == MN_INTEGER) {
	out->type = MN_INTEGER;
	if (op == MBC_ADD) out->u.l = (zlong)((zulong)a->u.l + (zulong)b->u.l);
	else if (op == MBC_SUB) out->u.l = (zlong)((zulong)a->u.l - (zulong)b->u.l);
	else if (op == MBC_MUL) out->u.l = (zlong)((zulong)a->u.l * (zulong)b->u.l);
	else if (op == MBC_DIV) {
	    if (b->u.l == 0) return PSH_JIT_RET_DIVZERO;
	    out->u.l = (b->u.l == -1) ? (zlong)(-(zulong)a->u.l) : (a->u.l / b->u.l);
	} else {
	    if (b->u.l == 0) return PSH_JIT_RET_DIVZERO;
	    out->u.l = (b->u.l == -1) ? 0 : (a->u.l % b->u.l);
	}
	return PSH_JIT_RET_OK;
    }
    {
	double da = (a->type == MN_INTEGER) ? (double)a->u.l : a->u.d;
	double db = (b->type == MN_INTEGER) ? (double)b->u.l : b->u.d;
	out->type = MN_FLOAT;
	if (op == MBC_ADD) out->u.d = da + db;
	else if (op == MBC_SUB) out->u.d = da - db;
	else if (op == MBC_MUL) out->u.d = da * db;
	else if (op == MBC_DIV) {
	    if (db == 0.0) return PSH_JIT_RET_DIVZERO;
	    out->u.d = da / db;
	} else {
	    if (db == 0.0) return PSH_JIT_RET_DIVZERO;
	    out->u.d = psh_math_fmod(da, db);
	}
	return PSH_JIT_RET_OK;
    }
}

static int
psh_jit_mixed_unary(unsigned op, const mnumber *a, mnumber *out)
{
    if (op == MBC_NEG) {
	if (a->type == MN_INTEGER) {
	    out->type = MN_INTEGER;
	    out->u.l = (zlong)(-(zulong)a->u.l);
	} else {
	    out->type = MN_FLOAT;
	    out->u.d = -a->u.d;
	}
	return PSH_JIT_RET_OK;
    }
    if (op == MBC_COMP) {
	zlong v;
	if (!psh_jit_to_zlong_safe(*a, &v))
	    return PSH_JIT_RET_INT_EXP;
	out->type = MN_INTEGER;
	out->u.l = ~v;
	return PSH_JIT_RET_OK;
    }
    /* MBC_NOT or MBC_TOBOOL */
    {
	int tr;
	if (a->type == MN_INTEGER) tr = (a->u.l != 0);
	else if (a->u.d > -2147483648.0 && a->u.d < 2147483648.0) tr = ((zlong)a->u.d != 0);
	else return PSH_JIT_RET_INT_EXP;
	out->type = MN_INTEGER;
	out->u.l = (op == MBC_NOT) ? !tr : tr;
	return PSH_JIT_RET_OK;
    }
}

static int
psh_jit_mixed_truthy(const mnumber *a, int *tr_out)
{
    if (a->type == MN_INTEGER) {
	*tr_out = (a->u.l != 0);
	return PSH_JIT_RET_OK;
    }
    if (a->u.d > -2147483648.0 && a->u.d < 2147483648.0) {
	*tr_out = ((zlong)a->u.d != 0);
	return PSH_JIT_RET_OK;
    }
    return PSH_JIT_RET_INT_EXP;
}

/* =========================================================================
 * Bytecode Stack-Depth & CFG Analysis (shared by Int & Mixed LVM JIT)
 * ========================================================================= */

#define PSH_JIT_MAX_OPS 256
#define PSH_JIT_MAX_STK 32

static int
psh_jit_analyze_lvm(const unsigned short *ops, unsigned nops,
		    int8_t *sp_at, uint8_t *is_target)
{
    unsigned q[PSH_JIT_MAX_OPS];
    unsigned qh = 0, qt = 0, i;

    if (nops == 0 || nops >= PSH_JIT_MAX_OPS)
	return 0;
    for (i = 0; i <= nops; i++) {
	sp_at[i] = -1;
	is_target[i] = 0;
    }
    sp_at[0] = 0;
    q[qt++] = 0;

    while (qh < qt) {
	unsigned pc = q[qh++];
	int sp = sp_at[pc];
	unsigned short ins = ops[pc];
	unsigned op = ins >> 8;
	unsigned arg = ins & 0xffU;
	int next_sp = sp;
	int fallthrough = 1;
	int jump_tgt = -1;
	int jump_sp = sp;

	switch (op) {
	case MBC_HALT:
	    fallthrough = 0;
	    break;
	case MBC_PUSH_CONST:
	case MBC_PUSH_FCONST:
	case MBC_LOAD_VAR:
	case MBC_PREINC:
	case MBC_PREDEC:
	case MBC_POSTINC:
	case MBC_POSTDEC:
	    next_sp = sp + 1;
	    break;
	case MBC_STORE_VAR:
	case MBC_C_ADD:
	case MBC_C_SUB:
	case MBC_C_MUL:
	case MBC_C_DIV:
	case MBC_C_MOD:
	case MBC_C_AND:
	case MBC_C_XOR:
	case MBC_C_OR:
	case MBC_C_SHL:
	case MBC_C_SHR:
	case MBC_NEG:
	case MBC_NOT:
	case MBC_COMP:
	case MBC_TOBOOL:
	case MBC_LOAD_ARR:
	case MBC_PREINC_ARR:
	case MBC_PREDEC_ARR:
	case MBC_POSTINC_ARR:
	case MBC_POSTDEC_ARR:
	    if (sp < 1) return 0;
	    next_sp = sp;
	    break;
	case MBC_POP:
	case LVM_SET_STATUS:
	    if (sp < 1) return 0;
	    next_sp = sp - 1;
	    break;
	case LVM_SET_LIT_STATUS:
	    next_sp = sp;
	    break;
	case MBC_ADD:
	case MBC_SUB:
	case MBC_MUL:
	case MBC_DIV:
	case MBC_MOD:
	case MBC_AND:
	case MBC_XOR:
	case MBC_OR:
	case MBC_SHL:
	case MBC_SHR:
	case MBC_LES:
	case MBC_LEQ:
	case MBC_GRE:
	case MBC_GEQ:
	case MBC_DEQ:
	case MBC_NEQ:
	case MBC_DXOR:
	case MBC_POWER:
	case MBC_STORE_ARR:
	case MBC_C_ADD_ARR:
	case MBC_C_SUB_ARR:
	case MBC_C_MUL_ARR:
	case MBC_C_DIV_ARR:
	case MBC_C_MOD_ARR:
	    if (sp < 2) return 0;
	    next_sp = sp - 1;
	    break;
	case MBC_CALL_FUNC: {
	    int argc = (int)(arg & 3U);
	    if (argc < 1 || sp < argc) return 0;
	    next_sp = sp - argc + 1;
	    break;
	}
	case MBC_JZ_KEEP:
	case MBC_JNZ_ONE:
	    if (sp < 1) return 0;
	    jump_tgt = (int)arg;
	    jump_sp = sp;
	    next_sp = sp - 1;
	    break;
	case MBC_JZ_POP:
	case LVM_JNZ_POP:
	    if (sp < 1) return 0;
	    jump_tgt = (int)arg;
	    jump_sp = sp - 1;
	    next_sp = sp - 1;
	    break;
	case MBC_JMP:
	    fallthrough = 0;
	    jump_tgt = (int)arg;
	    jump_sp = sp;
	    break;
	default:
	    return 0;
	}

	if (fallthrough) {
	    unsigned npc = pc + 1;
	    if (npc >= nops || next_sp < 0 || next_sp >= PSH_JIT_MAX_STK)
		return 0;
	    if (sp_at[npc] == -1) {
		sp_at[npc] = (int8_t)next_sp;
		q[qt++] = npc;
	    } else if (sp_at[npc] != next_sp) {
		return 0;
	    }
	}
	if (jump_tgt >= 0) {
	    unsigned tpc = (unsigned)jump_tgt;
	    if (tpc >= nops || jump_sp < 0 || jump_sp >= PSH_JIT_MAX_STK)
		return 0;
	    is_target[tpc] = 1;
	    if (sp_at[tpc] == -1) {
		sp_at[tpc] = (int8_t)jump_sp;
		q[qt++] = tpc;
	    } else if (sp_at[tpc] != jump_sp) {
		return 0;
	    }
	}
    }
    return 1;
}

/* =========================================================================
 * Tier 1: Pure-Integer LVM -> Native x86-64 JIT
 *
 * Frame layout (rsp 16-byte aligned after sub rsp, 248):
 *   r12         = zlong *regs
 *   rbx         = vars[0]  (if nvars > 0)
 *   r13         = vars[1]  (if nvars > 1)
 *   r14         = vars[2]  (if nvars > 2)
 *   r15         = vars[3]  (if nvars > 3)
 *   [rbp - 48]  = int *status_out
 *   [rbp - 56]  = int32_t last_status
 *   [rbp - 64]  = int32_t tick (init 8192)
 *   [rbp - 72]  = spill / temp
 *   [rbp - 80]  = spill / temp
 *   [rbp - 88]  = spill / temp
 *   [rbp - 96 - 8*k] = virtual stack slots d >= 7 (up to d = 31)
 *
 * Virtual stack slots 0..6 live directly in caller-saved registers:
 *   0=rax, 1=rcx, 2=rdx, 3=r8, 4=r9, 5=r10, 6=r11
 * ========================================================================= */

static const int int_vstk_regs[7] = {
    R_RAX, R_RCX, R_RDX, R_R8, R_R9, R_R10, R_R11
};
static const int int_var_regs[4] = {
    R_RBX, R_R13, R_R14, R_R15
};

static inline int
iv_in_reg(unsigned vid)
{
    return vid < 4U;
}

static inline int
iv_reg(unsigned vid)
{
    return int_var_regs[vid];
}

static inline int32_t
istk_off(int d)
{
    return -136 - (d - 7) * 8;
}

static inline void
istk_load_to(struct psh_x64_buf *b, int gpr, int d)
{
    if (d < 7)
	x_mov_rr(b, gpr, int_vstk_regs[d]);
    else
	x_mov_rm(b, gpr, R_RBP, istk_off(d));
}

static inline void
istk_store_from(struct psh_x64_buf *b, int d, int gpr)
{
    if (d < 7)
	x_mov_rr(b, int_vstk_regs[d], gpr);
    else
	x_mov_mr(b, R_RBP, istk_off(d), gpr);
}

static inline void
ivar_load_to(struct psh_x64_buf *b, int gpr, unsigned vid)
{
    if (iv_in_reg(vid))
	x_mov_rr(b, gpr, iv_reg(vid));
    else
	x_mov_rm(b, gpr, R_R12, (int32_t)(vid * 8U));
}

static inline void
ivar_store_from(struct psh_x64_buf *b, unsigned vid, int gpr)
{
    if (iv_in_reg(vid))
	x_mov_rr(b, iv_reg(vid), gpr);
    else
	x_mov_mr(b, R_R12, (int32_t)(vid * 8U), gpr);
}

static inline int
cmp_op_to_cc(unsigned op, int invert)
{
    int cc;
    switch (op) {
    case MBC_LES: cc = CC_L;  break;
    case MBC_LEQ: cc = CC_LE; break;
    case MBC_GRE: cc = CC_G;  break;
    case MBC_GEQ: cc = CC_GE; break;
    case MBC_DEQ: cc = CC_E;  break;
    default:      cc = CC_NE; break;
    }
    return invert ? (cc ^ 1) : cc;
}

static void
emit_int_flush_vars(struct psh_x64_buf *b, unsigned nvars, unsigned wmask)
{
    unsigned i;
    for (i = 0; i < nvars && i < 4U; i++) {
	if (wmask & (1U << i))
	    x_mov_mr(b, R_R12, (int32_t)(i * 8U), iv_reg(i));
    }
}

/* Save live virtual stack regs colliding with RAX/RCX/RDX when sp_keep > 0 */
static void
emit_int_save_live_callers(struct psh_x64_buf *b, int sp_keep, int save_all)
{
    int limit = save_all ? (sp_keep < 7 ? sp_keep : 7) : (sp_keep < 3 ? sp_keep : 3);
    int i;
    for (i = 0; i < limit; i++)
	x_mov_mr(b, R_RBP, -72 - i * 8, int_vstk_regs[i]);
}

static void
emit_int_rest_live_callers(struct psh_x64_buf *b, int sp_keep, int save_all)
{
    int limit = save_all ? (sp_keep < 7 ? sp_keep : 7) : (sp_keep < 3 ? sp_keep : 3);
    int i;
    for (i = 0; i < limit; i++)
	x_mov_rm(b, int_vstk_regs[i], R_RBP, -72 - i * 8);
}

psh_jit_lvm_int_fn
psh_jit_compile_lvm_int(const struct psh_jit_lvm_spec *spec)
{
    uint8_t code[PSH_X64_BUF_CAP];
    struct psh_x64_buf b;
    int8_t sp_at[PSH_JIT_MAX_OPS];
    uint8_t is_target[PSH_JIT_MAX_OPS];
    int32_t lbl_off[PSH_JIT_MAX_OPS + 8];
    unsigned nops = spec->nops;
    unsigned nvars = spec->nvars;
    unsigned wmask = spec->write_mask;
    const unsigned short *ops = spec->ops;
    const union mbc_const *consts = spec->consts;
    int lbl_exit_ok, lbl_exit_divzero, lbl_exit_intr, lbl_exit_fallback;
    unsigned pc, i;
    const int32_t frame_bytes = 344; /* 5 pushes (40) + 344 = 384 -> 16B aligned */

    if (!psh_jit_is_enabled())
	return NULL;
    if (!psh_jit_analyze_lvm(ops, nops, sp_at, is_target))
	return NULL;

    b.data = code;
    b.len = 0;
    b.cap = sizeof(code);
    b.err = 0;
    b.nfixups = 0;

    lbl_exit_ok       = (int)nops + 0;
    lbl_exit_divzero  = (int)nops + 1;
    lbl_exit_intr     = (int)nops + 2;
    lbl_exit_fallback = (int)nops + 3;
    for (i = 0; i < nops + 8; i++)
	lbl_off[i] = -1;

    /* Prologue */
    x_endbr64(&b);
    x_push(&b, R_RBP);
    x_mov_rr(&b, R_RBP, R_RSP);
    x_push(&b, R_RBX);
    x_push(&b, R_R12);
    x_push(&b, R_R13);
    x_push(&b, R_R14);
    x_push(&b, R_R15);
    x_alu_ri(&b, 5, R_RSP, frame_bytes);

    x_mov_rr(&b, R_R12, R_RDI);        /* r12 = regs */
    x_mov_mr(&b, R_RBP, -48, R_RSI);   /* [rbp-48] = status_out */
    x_mov32_mi(&b, R_RBP, -56, 0);     /* [rbp-56] = last_status */
    x_mov32_mi(&b, R_RBP, -64, 8192);  /* [rbp-64] = tick */

    for (i = 0; i < nvars && i < 4U; i++)
	x_mov_rm(&b, iv_reg(i), R_R12, (int32_t)(i * 8U));

    /* Body */
    for (pc = 0; pc < nops && !b.err; ) {
	int sp;
	unsigned short ins;
	unsigned op, arg;

	lbl_off[pc] = (int32_t)b.len;
	if (sp_at[pc] < 0) {
	    pc++;
	    continue;
	}
	sp = sp_at[pc];
	ins = ops[pc];
	op = ins >> 8;
	arg = ins & 0xffU;

	/* ---- Peephole 1: LOAD_VAR v; PUSH_CONST c; CMP; JZ_POP/JNZ_POP ---- */
	if (op == MBC_LOAD_VAR && pc + 3 < nops &&
	    !is_target[pc + 1] && !is_target[pc + 2] && !is_target[pc + 3] &&
	    (ops[pc + 1] >> 8) == MBC_PUSH_CONST &&
	    (ops[pc + 2] >> 8) >= MBC_LES && (ops[pc + 2] >> 8) <= MBC_NEQ &&
	    ((ops[pc + 3] >> 8) == MBC_JZ_POP || (ops[pc + 3] >> 8) == LVM_JNZ_POP)) {
	    int64_t cv = consts[ops[pc + 1] & 0xffU].l;
	    if (x_fits_i32(cv)) {
		unsigned cmp_op = ops[pc + 2] >> 8;
		int inv = ((ops[pc + 3] >> 8) == MBC_JZ_POP);
		int tgt = (int)(ops[pc + 3] & 0xffU);
		if (iv_in_reg(arg)) {
		    x_alu_ri(&b, 7, iv_reg(arg), (int32_t)cv);
		} else {
		    x_alu_mi32(&b, 7, R_R12, (int32_t)(arg * 8U), (int32_t)cv);
		}
		x_jcc_lbl(&b, cmp_op_to_cc(cmp_op, inv), tgt);
		pc += 4;
		continue;
	    }
	}

	/* ---- Peephole 2: LOAD_VAR a; LOAD_VAR b; CMP; JZ_POP/JNZ_POP ---- */
	if (op == MBC_LOAD_VAR && pc + 3 < nops &&
	    !is_target[pc + 1] && !is_target[pc + 2] && !is_target[pc + 3] &&
	    (ops[pc + 1] >> 8) == MBC_LOAD_VAR &&
	    (ops[pc + 2] >> 8) >= MBC_LES && (ops[pc + 2] >> 8) <= MBC_NEQ &&
	    ((ops[pc + 3] >> 8) == MBC_JZ_POP || (ops[pc + 3] >> 8) == LVM_JNZ_POP)) {
	    unsigned v1 = arg, v2 = ops[pc + 1] & 0xffU;
	    unsigned cmp_op = ops[pc + 2] >> 8;
	    int inv = ((ops[pc + 3] >> 8) == MBC_JZ_POP);
	    int tgt = (int)(ops[pc + 3] & 0xffU);
	    if (iv_in_reg(v1) && iv_in_reg(v2)) {
		x_alu_rr(&b, 0x39, iv_reg(v1), iv_reg(v2));
		x_jcc_lbl(&b, cmp_op_to_cc(cmp_op, inv), tgt);
		pc += 4;
		continue;
	    } else if (sp == 0) {
		ivar_load_to(&b, R_RAX, v1);
		if (iv_in_reg(v2))
		    x_alu_rr(&b, 0x39, R_RAX, iv_reg(v2));
		else {
		    x_mov_rm(&b, R_RCX, R_R12, (int32_t)(v2 * 8U));
		    x_alu_rr(&b, 0x39, R_RAX, R_RCX);
		}
		x_jcc_lbl(&b, cmp_op_to_cc(cmp_op, inv), tgt);
		pc += 4;
		continue;
	    }
	}

	/* ---- Peephole 3: LOAD_VAR v; PUSH_CONST c; AND; JZ_POP/JNZ_POP ---- */
	if (op == MBC_LOAD_VAR && pc + 3 < nops &&
	    !is_target[pc + 1] && !is_target[pc + 2] && !is_target[pc + 3] &&
	    (ops[pc + 1] >> 8) == MBC_PUSH_CONST &&
	    (ops[pc + 2] >> 8) == MBC_AND &&
	    ((ops[pc + 3] >> 8) == MBC_JZ_POP || (ops[pc + 3] >> 8) == LVM_JNZ_POP)) {
	    int64_t cv = consts[ops[pc + 1] & 0xffU].l;
	    if (iv_in_reg(arg) && x_fits_i32(cv)) {
		int cc = ((ops[pc + 3] >> 8) == MBC_JZ_POP) ? CC_E : CC_NE;
		int tgt = (int)(ops[pc + 3] & 0xffU);
		x_test_ri(&b, iv_reg(arg), (int32_t)cv);
		x_jcc_lbl(&b, cc, tgt);
		pc += 4;
		continue;
	    }
	}

	/* ---- Peephole 4: LOAD_VAR v; JZ_POP/JNZ_POP ---- */
	if (op == MBC_LOAD_VAR && pc + 1 < nops && !is_target[pc + 1] &&
	    ((ops[pc + 1] >> 8) == MBC_JZ_POP || (ops[pc + 1] >> 8) == LVM_JNZ_POP)) {
	    int cc = ((ops[pc + 1] >> 8) == MBC_JZ_POP) ? CC_E : CC_NE;
	    int tgt = (int)(ops[pc + 1] & 0xffU);
	    if (iv_in_reg(arg)) {
		x_test_rr(&b, iv_reg(arg), iv_reg(arg));
		x_jcc_lbl(&b, cc, tgt);
		pc += 2;
		continue;
	    }
	}

	/* ---- Peephole 5: PREINC/POSTINC/PREDEC/POSTDEC v; POP ---- */
	if ((op == MBC_PREINC || op == MBC_POSTINC ||
	     op == MBC_PREDEC || op == MBC_POSTDEC) &&
	    pc + 1 < nops && !is_target[pc + 1] &&
	    (ops[pc + 1] >> 8) == MBC_POP) {
	    int ext = (op == MBC_PREINC || op == MBC_POSTINC) ? 0 : 5;
	    if (iv_in_reg(arg))
		x_alu_ri(&b, ext, iv_reg(arg), 1);
	    else
		x_alu_mi32(&b, ext, R_R12, (int32_t)(arg * 8U), 1);
	    pc += 2;
	    continue;
	}

	/* ---- Peephole 6: PUSH_CONST c; C_ADD/C_SUB/C_SHL/C_SHR v; POP ---- */
	if (op == MBC_PUSH_CONST && pc + 2 < nops &&
	    !is_target[pc + 1] && !is_target[pc + 2] &&
	    (ops[pc + 2] >> 8) == MBC_POP) {
	    unsigned op1 = ops[pc + 1] >> 8;
	    unsigned v = ops[pc + 1] & 0xffU;
	    int64_t cv = consts[arg].l;
	    if ((op1 == MBC_C_ADD || op1 == MBC_C_SUB) && x_fits_i32(cv)) {
		int ext = (op1 == MBC_C_ADD) ? 0 : 5;
		if (iv_in_reg(v))
		    x_alu_ri(&b, ext, iv_reg(v), (int32_t)cv);
		else
		    x_alu_mi32(&b, ext, R_R12, (int32_t)(v * 8U), (int32_t)cv);
		pc += 3;
		continue;
	    }
	    if ((op1 == MBC_C_SHL || op1 == MBC_C_SHR) && iv_in_reg(v)) {
		int ext = (op1 == MBC_C_SHL) ? 4 : 7;
		x_shift_imm(&b, ext, iv_reg(v), (uint8_t)cv);
		pc += 3;
		continue;
	    }
	}

	/* ---- Peephole 7: PUSH_CONST c; binary op (ADD/SUB/MUL/AND/OR/XOR/SHL/SHR) ---- */
	if (op == MBC_PUSH_CONST && sp >= 1 && sp <= 7 &&
	    pc + 1 < nops && !is_target[pc + 1]) {
	    unsigned op1 = ops[pc + 1] >> 8;
	    int64_t cv = consts[arg].l;
	    int dreg = int_vstk_regs[sp - 1];
	    if (x_fits_i32(cv)) {
		if (op1 == MBC_ADD)      { x_alu_ri(&b, 0, dreg, (int32_t)cv); pc += 2; continue; }
		if (op1 == MBC_SUB)      { x_alu_ri(&b, 5, dreg, (int32_t)cv); pc += 2; continue; }
		if (op1 == MBC_AND)      { x_alu_ri(&b, 4, dreg, (int32_t)cv); pc += 2; continue; }
		if (op1 == MBC_OR)       { x_alu_ri(&b, 1, dreg, (int32_t)cv); pc += 2; continue; }
		if (op1 == MBC_XOR)      { x_alu_ri(&b, 6, dreg, (int32_t)cv); pc += 2; continue; }
		if (op1 == MBC_MUL)      { x_imul_rri(&b, dreg, dreg, (int32_t)cv); pc += 2; continue; }
		if (op1 == MBC_SHL)      { x_shift_imm(&b, 4, dreg, (uint8_t)cv); pc += 2; continue; }
		if (op1 == MBC_SHR)      { x_shift_imm(&b, 7, dreg, (uint8_t)cv); pc += 2; continue; }
	    }
	}

	/* ---- Peephole 8: STORE_VAR v; POP (avoid reloading stack) ---- */
	if (op == MBC_STORE_VAR && pc + 1 < nops && !is_target[pc + 1] &&
	    (ops[pc + 1] >> 8) == MBC_POP) {
	    int d = sp - 1;
	    if (d < 7)
		ivar_store_from(&b, arg, int_vstk_regs[d]);
	    else {
		if (iv_in_reg(arg))
		    x_mov_rm(&b, iv_reg(arg), R_RBP, istk_off(d));
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		    x_mov_mr(&b, R_R12, (int32_t)(arg * 8U), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    pc += 2;
	    continue;
	}

	/* ---- General opcode emission ---- */
	switch (op) {
	case MBC_HALT:
	    x_jmp_lbl(&b, lbl_exit_ok);
	    break;
	case MBC_PUSH_CONST: {
	    int64_t cv = consts[arg].l;
	    if (sp < 7) {
		x_mov_ri(&b, int_vstk_regs[sp], cv);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_ri(&b, R_RAX, cv);
		x_mov_mr(&b, R_RBP, istk_off(sp), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_LOAD_VAR:
	    if (sp < 7) {
		ivar_load_to(&b, int_vstk_regs[sp], arg);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		ivar_load_to(&b, R_RAX, arg);
		x_mov_mr(&b, R_RBP, istk_off(sp), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	case MBC_STORE_VAR: {
	    int d = sp - 1;
	    if (d < 7) {
		ivar_store_from(&b, arg, int_vstk_regs[d]);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		ivar_store_from(&b, arg, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_PREINC:
	case MBC_PREDEC: {
	    int ext = (op == MBC_PREINC) ? 0 : 5;
	    if (iv_in_reg(arg)) {
		x_alu_ri(&b, ext, iv_reg(arg), 1);
		if (sp < 7) x_mov_rr(&b, int_vstk_regs[sp], iv_reg(arg));
		else x_mov_mr(&b, R_RBP, istk_off(sp), iv_reg(arg));
	    } else {
		x_alu_mi32(&b, ext, R_R12, (int32_t)(arg * 8U), 1);
		if (sp < 7) x_mov_rm(&b, int_vstk_regs[sp], R_R12, (int32_t)(arg * 8U));
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_R12, (int32_t)(arg * 8U));
		    x_mov_mr(&b, R_RBP, istk_off(sp), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    break;
	}
	case MBC_POSTINC:
	case MBC_POSTDEC: {
	    int ext = (op == MBC_POSTINC) ? 0 : 5;
	    if (iv_in_reg(arg)) {
		if (sp < 7) x_mov_rr(&b, int_vstk_regs[sp], iv_reg(arg));
		else x_mov_mr(&b, R_RBP, istk_off(sp), iv_reg(arg));
		x_alu_ri(&b, ext, iv_reg(arg), 1);
	    } else {
		if (sp < 7) x_mov_rm(&b, int_vstk_regs[sp], R_R12, (int32_t)(arg * 8U));
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_R12, (int32_t)(arg * 8U));
		    x_mov_mr(&b, R_RBP, istk_off(sp), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
		x_alu_mi32(&b, ext, R_R12, (int32_t)(arg * 8U), 1);
	    }
	    break;
	}
	case MBC_C_ADD:
	case MBC_C_SUB:
	case MBC_C_MUL:
	case MBC_C_AND:
	case MBC_C_XOR:
	case MBC_C_OR: {
	    int d = sp - 1;
	    int use_spill = (d >= 7 || !iv_in_reg(arg));
	    if (!use_spill) {
		int vreg = iv_reg(arg), rreg = int_vstk_regs[d];
		if (op == MBC_C_ADD)      x_alu_rr(&b, 0x01, vreg, rreg);
		else if (op == MBC_C_SUB) x_alu_rr(&b, 0x29, vreg, rreg);
		else if (op == MBC_C_MUL) x_imul_rr(&b, vreg, rreg);
		else if (op == MBC_C_AND) x_alu_rr(&b, 0x21, vreg, rreg);
		else if (op == MBC_C_XOR) x_alu_rr(&b, 0x31, vreg, rreg);
		else                      x_alu_rr(&b, 0x09, vreg, rreg);
		x_mov_rr(&b, rreg, vreg);
	    } else {
		emit_int_save_live_callers(&b, d, 0);
		istk_load_to(&b, R_RCX, d);
		ivar_load_to(&b, R_RAX, arg);
		if (op == MBC_C_ADD)      x_alu_rr(&b, 0x01, R_RAX, R_RCX);
		else if (op == MBC_C_SUB) x_alu_rr(&b, 0x29, R_RAX, R_RCX);
		else if (op == MBC_C_MUL) x_imul_rr(&b, R_RAX, R_RCX);
		else if (op == MBC_C_AND) x_alu_rr(&b, 0x21, R_RAX, R_RCX);
		else if (op == MBC_C_XOR) x_alu_rr(&b, 0x31, R_RAX, R_RCX);
		else                      x_alu_rr(&b, 0x09, R_RAX, R_RCX);
		ivar_store_from(&b, arg, R_RAX);
		x_mov_mr(&b, R_RBP, -128, R_RAX);
		emit_int_rest_live_callers(&b, d, 0);
		if (d < 7) {
		    x_mov_rm(&b, int_vstk_regs[d], R_RBP, -128);
		} else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -128);
		    x_mov_mr(&b, R_RBP, istk_off(d), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    break;
	}
	case MBC_C_SHL:
	case MBC_C_SHR: {
	    int d = sp - 1;
	    int ext = (op == MBC_C_SHL) ? 4 : 7;
	    emit_int_save_live_callers(&b, sp, 0);
	    if (d < 3) x_mov_rm(&b, R_RCX, R_RBP, -72 - d * 8);
	    else istk_load_to(&b, R_RCX, d);
	    ivar_load_to(&b, R_RAX, arg);
	    x_shift_cl(&b, ext, R_RAX);
	    ivar_store_from(&b, arg, R_RAX);
	    x_mov_mr(&b, R_RBP, -128, R_RAX);
	    emit_int_rest_live_callers(&b, d, 0);
	    if (d < 7) {
		x_mov_rm(&b, int_vstk_regs[d], R_RBP, -128);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -128);
		x_mov_mr(&b, R_RBP, istk_off(d), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_C_DIV:
	case MBC_C_MOD: {
	    int d = sp - 1;
	    size_t j_norm, j_done;
	    emit_int_save_live_callers(&b, sp, 0);
	    if (d < 3) x_mov_rm(&b, R_RCX, R_RBP, -72 - d * 8);
	    else istk_load_to(&b, R_RCX, d);
	    ivar_load_to(&b, R_RAX, arg);
	    x_test_rr(&b, R_RCX, R_RCX);
	    x_jcc_lbl(&b, CC_E, lbl_exit_divzero);
	    x_alu_ri(&b, 7, R_RCX, -1);
	    j_norm = x_jcc_rel8(&b, CC_NE);
	    if (op == MBC_C_DIV) x_neg_r(&b, R_RAX);
	    else x_mov_ri(&b, R_RAX, 0);
	    j_done = x_jmp_rel8(&b);
	    x_patch_rel8(&b, j_norm);
	    x_cqo(&b);
	    x_idiv_r(&b, R_RCX);
	    if (op == MBC_C_MOD) x_mov_rr(&b, R_RAX, R_RDX);
	    x_patch_rel8(&b, j_done);
	    ivar_store_from(&b, arg, R_RAX);
	    x_mov_mr(&b, R_RBP, -128, R_RAX);
	    emit_int_rest_live_callers(&b, d, 0);
	    if (d < 7) x_mov_rm(&b, int_vstk_regs[d], R_RBP, -128);
	    else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -128);
		x_mov_mr(&b, R_RBP, istk_off(d), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_NEG:
	case MBC_COMP:
	case MBC_NOT:
	case MBC_TOBOOL: {
	    int d = sp - 1;
	    if (d < 7) {
		int r = int_vstk_regs[d];
		if (op == MBC_NEG) x_neg_r(&b, r);
		else if (op == MBC_COMP) x_not_r(&b, r);
		else {
		    x_test_rr(&b, r, r);
		    x_setcc_zx(&b, (op == MBC_NOT) ? CC_E : CC_NE, r);
		}
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		if (op == MBC_NEG) x_neg_r(&b, R_RAX);
		else if (op == MBC_COMP) x_not_r(&b, R_RAX);
		else {
		    x_test_rr(&b, R_RAX, R_RAX);
		    x_setcc_zx(&b, (op == MBC_NOT) ? CC_E : CC_NE, R_RAX);
		}
		x_mov_mr(&b, R_RBP, istk_off(d), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_POP:
	    break;
	case MBC_ADD:
	case MBC_SUB:
	case MBC_MUL:
	case MBC_AND:
	case MBC_XOR:
	case MBC_OR: {
	    int da = sp - 2, db = sp - 1;
	    if (db < 7) {
		int ra = int_vstk_regs[da], rb = int_vstk_regs[db];
		if (op == MBC_ADD)      x_alu_rr(&b, 0x01, ra, rb);
		else if (op == MBC_SUB) x_alu_rr(&b, 0x29, ra, rb);
		else if (op == MBC_MUL) x_imul_rr(&b, ra, rb);
		else if (op == MBC_AND) x_alu_rr(&b, 0x21, ra, rb);
		else if (op == MBC_XOR) x_alu_rr(&b, 0x31, ra, rb);
		else                    x_alu_rr(&b, 0x09, ra, rb);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_mr(&b, R_RBP, -80, R_RCX);
		istk_load_to(&b, R_RAX, da);
		istk_load_to(&b, R_RCX, db);
		if (op == MBC_ADD)      x_alu_rr(&b, 0x01, R_RAX, R_RCX);
		else if (op == MBC_SUB) x_alu_rr(&b, 0x29, R_RAX, R_RCX);
		else if (op == MBC_MUL) x_imul_rr(&b, R_RAX, R_RCX);
		else if (op == MBC_AND) x_alu_rr(&b, 0x21, R_RAX, R_RCX);
		else if (op == MBC_XOR) x_alu_rr(&b, 0x31, R_RAX, R_RCX);
		else                    x_alu_rr(&b, 0x09, R_RAX, R_RCX);
		x_mov_mr(&b, R_RBP, -128, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
		x_mov_rm(&b, R_RCX, R_RBP, -80);
		if (da < 7) x_mov_rm(&b, int_vstk_regs[da], R_RBP, -128);
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -128);
		    x_mov_mr(&b, R_RBP, istk_off(da), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    break;
	}
	case MBC_DIV:
	case MBC_MOD: {
	    int da = sp - 2, db = sp - 1;
	    size_t j_norm, j_done;
	    if (da == 0) {
		/* Fast zero-spill case: a=rax, b=rcx, rdx dead! */
		x_test_rr(&b, R_RCX, R_RCX);
		x_jcc_lbl(&b, CC_E, lbl_exit_divzero);
		x_alu_ri(&b, 7, R_RCX, -1);
		j_norm = x_jcc_rel8(&b, CC_NE);
		if (op == MBC_DIV) x_neg_r(&b, R_RAX);
		else x_mov_ri(&b, R_RAX, 0);
		j_done = x_jmp_rel8(&b);
		x_patch_rel8(&b, j_norm);
		x_cqo(&b);
		x_idiv_r(&b, R_RCX);
		if (op == MBC_MOD) x_mov_rr(&b, R_RAX, R_RDX);
		x_patch_rel8(&b, j_done);
	    } else {
		emit_int_save_live_callers(&b, sp, 0);
		if (db < 3) x_mov_rm(&b, R_RCX, R_RBP, -72 - db * 8);
		else istk_load_to(&b, R_RCX, db);
		if (da < 3) x_mov_rm(&b, R_RAX, R_RBP, -72 - da * 8);
		else istk_load_to(&b, R_RAX, da);
		x_test_rr(&b, R_RCX, R_RCX);
		x_jcc_lbl(&b, CC_E, lbl_exit_divzero);
		x_alu_ri(&b, 7, R_RCX, -1);
		j_norm = x_jcc_rel8(&b, CC_NE);
		if (op == MBC_DIV) x_neg_r(&b, R_RAX);
		else x_mov_ri(&b, R_RAX, 0);
		j_done = x_jmp_rel8(&b);
		x_patch_rel8(&b, j_norm);
		x_cqo(&b);
		x_idiv_r(&b, R_RCX);
		if (op == MBC_MOD) x_mov_rr(&b, R_RAX, R_RDX);
		x_patch_rel8(&b, j_done);
		x_mov_mr(&b, R_RBP, -128, R_RAX);
		emit_int_rest_live_callers(&b, da, 0);
		if (da < 7) x_mov_rm(&b, int_vstk_regs[da], R_RBP, -128);
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -128);
		    x_mov_mr(&b, R_RBP, istk_off(da), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    break;
	}
	case MBC_SHL:
	case MBC_SHR: {
	    int da = sp - 2, db = sp - 1;
	    int ext = (op == MBC_SHL) ? 4 : 7;
	    if (da == 0) {
		x_shift_cl(&b, ext, R_RAX);
	    } else {
		emit_int_save_live_callers(&b, sp, 0);
		if (db < 3) x_mov_rm(&b, R_RCX, R_RBP, -72 - db * 8);
		else istk_load_to(&b, R_RCX, db);
		if (da < 3) x_mov_rm(&b, R_RAX, R_RBP, -72 - da * 8);
		else istk_load_to(&b, R_RAX, da);
		x_shift_cl(&b, ext, R_RAX);
		x_mov_mr(&b, R_RBP, -128, R_RAX);
		emit_int_rest_live_callers(&b, da, 0);
		if (da < 7) x_mov_rm(&b, int_vstk_regs[da], R_RBP, -128);
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -128);
		    x_mov_mr(&b, R_RBP, istk_off(da), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    break;
	}
	case MBC_LES:
	case MBC_LEQ:
	case MBC_GRE:
	case MBC_GEQ:
	case MBC_DEQ:
	case MBC_NEQ: {
	    int da = sp - 2, db = sp - 1;
	    int cc = cmp_op_to_cc(op, 0);
	    if (db < 7) {
		int ra = int_vstk_regs[da], rb = int_vstk_regs[db];
		x_alu_rr(&b, 0x39, ra, rb);
		x_setcc_zx(&b, cc, ra);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_mr(&b, R_RBP, -80, R_RCX);
		istk_load_to(&b, R_RAX, da);
		istk_load_to(&b, R_RCX, db);
		x_alu_rr(&b, 0x39, R_RAX, R_RCX);
		x_setcc_zx(&b, cc, R_RAX);
		x_mov_mr(&b, R_RBP, -128, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
		x_mov_rm(&b, R_RCX, R_RBP, -80);
		if (da < 7) x_mov_rm(&b, int_vstk_regs[da], R_RBP, -128);
		else {
		    x_mov_mr(&b, R_RBP, -72, R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -128);
		    x_mov_mr(&b, R_RBP, istk_off(da), R_RAX);
		    x_mov_rm(&b, R_RAX, R_RBP, -72);
		}
	    }
	    break;
	}
	case MBC_DXOR: {
	    int da = sp - 2, db = sp - 1;
	    emit_int_save_live_callers(&b, sp, 0);
	    if (da < 3) x_mov_rm(&b, R_RAX, R_RBP, -72 - da * 8);
	    else istk_load_to(&b, R_RAX, da);
	    if (db < 3) x_mov_rm(&b, R_RCX, R_RBP, -72 - db * 8);
	    else istk_load_to(&b, R_RCX, db);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_setcc_zx(&b, CC_NE, R_RAX);
	    x_test_rr(&b, R_RCX, R_RCX);
	    x_setcc_zx(&b, CC_NE, R_RCX);
	    x_alu_rr(&b, 0x31, R_RAX, R_RCX);
	    x_mov_mr(&b, R_RBP, -128, R_RAX);
	    emit_int_rest_live_callers(&b, da, 0);
	    if (da < 7) x_mov_rm(&b, int_vstk_regs[da], R_RBP, -128);
	    else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -128);
		x_mov_mr(&b, R_RBP, istk_off(da), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_POWER: {
	    int da = sp - 2, db = sp - 1;
	    emit_int_save_live_callers(&b, sp, 1);
	    if (da < 7) x_mov_rm(&b, R_RDI, R_RBP, -72 - da * 8);
	    else istk_load_to(&b, R_RDI, da);
	    if (db < 7) x_mov_rm(&b, R_RSI, R_RBP, -72 - db * 8);
	    else istk_load_to(&b, R_RSI, db);
	    x_lea_rm(&b, R_RDX, R_RBP, -128);
	    x_call_abs(&b, (void *)psh_jit_int_pow_helper);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_jcc_lbl(&b, CC_E, lbl_exit_fallback);
	    emit_int_rest_live_callers(&b, da, 1);
	    if (da < 7) x_mov_rm(&b, int_vstk_regs[da], R_RBP, -128);
	    else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -128);
		x_mov_mr(&b, R_RBP, istk_off(da), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case MBC_JZ_KEEP: {
	    int d = sp - 1;
	    if (d < 7) {
		int r = int_vstk_regs[d];
		x_test_rr(&b, r, r);
		x_jcc_lbl(&b, CC_E, (int)arg);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		x_test_rr(&b, R_RAX, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
		x_jcc_lbl(&b, CC_E, (int)arg);
	    }
	    break;
	}
	case MBC_JNZ_ONE: {
	    int d = sp - 1;
	    size_t j_zero;
	    if (d < 7) {
		int r = int_vstk_regs[d];
		x_test_rr(&b, r, r);
		j_zero = x_jcc_rel8(&b, CC_E);
		x_mov_ri(&b, r, 1);
		x_jmp_lbl(&b, (int)arg);
		x_patch_rel8(&b, j_zero);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		x_test_rr(&b, R_RAX, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
		j_zero = x_jcc_rel8(&b, CC_E);
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_ri(&b, R_RAX, 1);
		x_mov_mr(&b, R_RBP, istk_off(d), R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
		x_jmp_lbl(&b, (int)arg);
		x_patch_rel8(&b, j_zero);
	    }
	    break;
	}
	case MBC_JZ_POP:
	case LVM_JNZ_POP: {
	    int d = sp - 1;
	    int cc = (op == MBC_JZ_POP) ? CC_E : CC_NE;
	    if (d < 7) {
		x_test_rr(&b, int_vstk_regs[d], int_vstk_regs[d]);
		x_jcc_lbl(&b, cc, (int)arg);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		x_test_rr(&b, R_RAX, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
		x_jcc_lbl(&b, cc, (int)arg);
	    }
	    break;
	}
	case MBC_JMP:
	    if (arg <= pc) {
		size_t j_fast;
		x_sub32_mi(&b, R_RBP, -64, 1);
		j_fast = x_jcc_rel8(&b, CC_NE);
		x_mov32_mi(&b, R_RBP, -64, 8192);
		emit_int_save_live_callers(&b, sp, 1);
		x_call_abs(&b, (void *)psh_jit_poll_interrupt);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_intr);
		emit_int_rest_live_callers(&b, sp, 1);
		x_patch_rel8(&b, j_fast);
	    }
	    x_jmp_lbl(&b, (int)arg);
	    break;
	case LVM_SET_STATUS: {
	    int d = sp - 1;
	    if (d < 7) {
		int r = int_vstk_regs[d];
		x_test_rr(&b, r, r);
		x_setcc_zx(&b, CC_E, r);
		x_mov32_mr(&b, R_RBP, -56, r);
	    } else {
		x_mov_mr(&b, R_RBP, -72, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, istk_off(d));
		x_test_rr(&b, R_RAX, R_RAX);
		x_setcc_zx(&b, CC_E, R_RAX);
		x_mov32_mr(&b, R_RBP, -56, R_RAX);
		x_mov_rm(&b, R_RAX, R_RBP, -72);
	    }
	    break;
	}
	case LVM_SET_LIT_STATUS:
	    x_mov32_mi(&b, R_RBP, -56, (int32_t)arg);
	    break;
	default:
	    return NULL;
	}
	pc++;
    }

    /* Exit blocks */
    lbl_off[lbl_exit_ok] = (int32_t)b.len;
    emit_int_flush_vars(&b, nvars, wmask);
    x_mov_rm(&b, R_RDX, R_RBP, -48);
    x_mov32_rm(&b, R_RCX, R_RBP, -56);
    x_mov32_mr(&b, R_RDX, 0, R_RCX);
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_OK);
    x_alu_ri(&b, 0, R_RSP, frame_bytes);
    x_pop(&b, R_R15); x_pop(&b, R_R14); x_pop(&b, R_R13);
    x_pop(&b, R_R12); x_pop(&b, R_RBX); x_pop(&b, R_RBP);
    x_ret(&b);

    lbl_off[lbl_exit_divzero] = (int32_t)b.len;
    emit_int_flush_vars(&b, nvars, wmask);
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_DIVZERO);
    x_alu_ri(&b, 0, R_RSP, frame_bytes);
    x_pop(&b, R_R15); x_pop(&b, R_R14); x_pop(&b, R_R13);
    x_pop(&b, R_R12); x_pop(&b, R_RBX); x_pop(&b, R_RBP);
    x_ret(&b);

    lbl_off[lbl_exit_intr] = (int32_t)b.len;
    emit_int_flush_vars(&b, nvars, wmask);
    x_mov_rm(&b, R_RDX, R_RBP, -48);
    x_mov32_rm(&b, R_RCX, R_RBP, -56);
    x_mov32_mr(&b, R_RDX, 0, R_RCX);
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_INTR);
    x_alu_ri(&b, 0, R_RSP, frame_bytes);
    x_pop(&b, R_R15); x_pop(&b, R_R14); x_pop(&b, R_R13);
    x_pop(&b, R_R12); x_pop(&b, R_RBX); x_pop(&b, R_RBP);
    x_ret(&b);

    lbl_off[lbl_exit_fallback] = (int32_t)b.len;
    emit_int_flush_vars(&b, nvars, wmask);
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_FALLBACK);
    x_alu_ri(&b, 0, R_RSP, frame_bytes);
    x_pop(&b, R_R15); x_pop(&b, R_R14); x_pop(&b, R_R13);
    x_pop(&b, R_R12); x_pop(&b, R_RBX); x_pop(&b, R_RBP);
    x_ret(&b);

    if (b.err || !x_resolve_fixups(&b, lbl_off, nops + 8))
	return NULL;
    return (psh_jit_lvm_int_fn)psh_jit_publish(b.data, b.len);
}

/* =========================================================================
 * Tier 2: Mixed Int+Float + Shadow Numeric Array + MathFunc LVM -> x86-64 JIT
 *
 * Frame layout (rsp 16-byte aligned after sub rsp, 616):
 *   r12 = struct psh_jit_mixed_ctx *ctx
 *   r13 = ctx->regs (mnumber *)
 *   r14 = ctx->arr_views (struct psh_num_arr_view *)
 *   [rbp - 48] = int32_t last_status
 *   [rbp - 56] = int32_t tick (init 8192)
 *   [rbp - 80 - 16*d] = mnumber stk[d]  (d = 0..31 -> 512 bytes)
 * ========================================================================= */

enum {
    JT_NONE  = 0,
    JT_INT   = 1,
    JT_FLOAT = 2,
    JT_DYN   = 3
};

static inline int32_t
mstk_off(int d)
{
    return -80 - d * 16;
}

static inline uint8_t
jt_join(uint8_t a, uint8_t b)
{
    if (a == JT_NONE) return b;
    if (b == JT_NONE) return a;
    return (a == b) ? a : JT_DYN;
}

static inline uint8_t
jt_arith(uint8_t a, uint8_t b)
{
    if (a == JT_INT && b == JT_INT) return JT_INT;
    if (a == JT_FLOAT || b == JT_FLOAT) return JT_FLOAT;
    return JT_DYN;
}

static int
psh_jit_infer_mixed_types(const struct psh_jit_lvm_spec *spec,
			  const int8_t *sp_at,
			  uint8_t ty_at[PSH_JIT_MAX_OPS][PSH_JIT_MAX_STK])
{
    unsigned nops = spec->nops;
    const unsigned short *ops = spec->ops;
    const unsigned char *vkind = spec->vkind;
    int changed = 1;
    unsigned pc, iter = 0;

    memset(ty_at, 0, sizeof(uint8_t) * PSH_JIT_MAX_OPS * PSH_JIT_MAX_STK);

    while (changed && iter++ < 64) {
	changed = 0;
	for (pc = 0; pc < nops; pc++) {
	    int sp = sp_at[pc];
	    unsigned short ins;
	    unsigned op, arg;
	    uint8_t nxt[PSH_JIT_MAX_STK];
	    int nsp = sp, fall = 1, jtgt = -1, jsp = sp;
	    uint8_t jnxt[PSH_JIT_MAX_STK];

	    if (sp < 0)
		continue;
	    ins = ops[pc];
	    op = ins >> 8;
	    arg = ins & 0xffU;
	    memcpy(nxt, ty_at[pc], (size_t)sp);

	    switch (op) {
	    case MBC_HALT:
		fall = 0;
		break;
	    case MBC_PUSH_CONST:
		nxt[sp] = JT_INT;
		nsp = sp + 1;
		break;
	    case MBC_PUSH_FCONST:
		nxt[sp] = JT_FLOAT;
		nsp = sp + 1;
		break;
	    case MBC_LOAD_VAR:
	    case MBC_PREINC:
	    case MBC_PREDEC:
	    case MBC_POSTINC:
	    case MBC_POSTDEC:
		nxt[sp] = (vkind[arg] == 1) ? JT_INT : JT_FLOAT;
		nsp = sp + 1;
		break;
	    case MBC_STORE_VAR:
	    case MBC_C_ADD:
	    case MBC_C_SUB:
	    case MBC_C_MUL:
	    case MBC_C_DIV:
	    case MBC_C_MOD:
	    case MBC_C_AND:
	    case MBC_C_XOR:
	    case MBC_C_OR:
	    case MBC_C_SHL:
	    case MBC_C_SHR:
		nxt[sp - 1] = (vkind[arg] == 1) ? JT_INT : JT_FLOAT;
		break;
	    case MBC_NEG:
		/* preserves type */
		break;
	    case MBC_NOT:
	    case MBC_COMP:
	    case MBC_TOBOOL:
		nxt[sp - 1] = JT_INT;
		break;
	    case MBC_POP:
	    case LVM_SET_STATUS:
		nsp = sp - 1;
		break;
	    case LVM_SET_LIT_STATUS:
		break;
	    case MBC_ADD:
	    case MBC_SUB:
	    case MBC_MUL:
	    case MBC_DIV:
	    case MBC_MOD:
		nxt[sp - 2] = jt_arith(nxt[sp - 2], nxt[sp - 1]);
		nsp = sp - 1;
		break;
	    case MBC_AND:
	    case MBC_XOR:
	    case MBC_OR:
	    case MBC_SHL:
	    case MBC_SHR:
	    case MBC_LES:
	    case MBC_LEQ:
	    case MBC_GRE:
	    case MBC_GEQ:
	    case MBC_DEQ:
	    case MBC_NEQ:
	    case MBC_DXOR:
		nxt[sp - 2] = JT_INT;
		nsp = sp - 1;
		break;
	    case MBC_POWER:
		nxt[sp - 2] = JT_DYN;
		nsp = sp - 1;
		break;
	    case MBC_LOAD_ARR:
	    case MBC_PREINC_ARR:
	    case MBC_PREDEC_ARR:
	    case MBC_POSTINC_ARR:
	    case MBC_POSTDEC_ARR:
		nxt[sp - 1] = JT_DYN;
		break;
	    case MBC_STORE_ARR:
		nxt[sp - 2] = nxt[sp - 1];
		nsp = sp - 1;
		break;
	    case MBC_C_ADD_ARR:
	    case MBC_C_SUB_ARR:
	    case MBC_C_MUL_ARR:
	    case MBC_C_DIV_ARR:
	    case MBC_C_MOD_ARR:
		nxt[sp - 2] = JT_DYN;
		nsp = sp - 1;
		break;
	    case MBC_CALL_FUNC: {
		int argc = (int)(arg & 3U);
		nxt[sp - argc] = JT_DYN;
		nsp = sp - argc + 1;
		break;
	    }
	    case MBC_JZ_KEEP:
	    case MBC_JNZ_ONE:
		memcpy(jnxt, nxt, (size_t)sp);
		jnxt[sp - 1] = JT_INT;
		jtgt = (int)arg;
		jsp = sp;
		nsp = sp - 1;
		break;
	    case MBC_JZ_POP:
	    case LVM_JNZ_POP:
		memcpy(jnxt, nxt, (size_t)(sp - 1));
		jtgt = (int)arg;
		jsp = sp - 1;
		nsp = sp - 1;
		break;
	    case MBC_JMP:
		memcpy(jnxt, nxt, (size_t)sp);
		fall = 0;
		jtgt = (int)arg;
		jsp = sp;
		break;
	    default:
		return 0;
	    }

	    if (fall) {
		int k;
		for (k = 0; k < nsp; k++) {
		    uint8_t j = jt_join(ty_at[pc + 1][k], nxt[k]);
		    if (j != ty_at[pc + 1][k]) {
			ty_at[pc + 1][k] = j;
			changed = 1;
		    }
		}
	    }
	    if (jtgt >= 0) {
		int k;
		for (k = 0; k < jsp; k++) {
		    uint8_t j = jt_join(ty_at[jtgt][k], jnxt[k]);
		    if (j != ty_at[jtgt][k]) {
			ty_at[jtgt][k] = j;
			changed = 1;
		    }
		}
	    }
	}
    }
    return !changed;
}

/* Load a stack slot `d` (of type `ty`) as double into `xmm` (clobbers rax). */
static void
emit_mixed_load_double(struct psh_x64_buf *b, int xmm, int d, uint8_t ty)
{
    int32_t off = mstk_off(d);
    if (ty == JT_FLOAT) {
	x_movsd_xm(b, xmm, R_RBP, off + MNUM_OFF_U);
    } else if (ty == JT_INT) {
	x_mov_rm(b, R_RAX, R_RBP, off + MNUM_OFF_U);
	x_cvtsi2sd_xr(b, xmm, R_RAX);
    } else {
	size_t j_flt, j_done;
	x_cmp32_mi(b, R_RBP, off + MNUM_OFF_TYPE, MN_INTEGER);
	j_flt = x_jcc_rel8(b, CC_NE);
	x_mov_rm(b, R_RAX, R_RBP, off + MNUM_OFF_U);
	x_cvtsi2sd_xr(b, xmm, R_RAX);
	j_done = x_jmp_rel8(b);
	x_patch_rel8(b, j_flt);
	x_movsd_xm(b, xmm, R_RBP, off + MNUM_OFF_U);
	x_patch_rel8(b, j_done);
    }
}

/* Ensure stack slot `d` has a valid mnumber tag stored at [rbp + off + MNUM_OFF_TYPE]. */
static inline void
emit_mixed_box_slot(struct psh_x64_buf *b, int d, uint8_t ty)
{
    if (ty == JT_INT)
	x_mov32_mi(b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
    else if (ty == JT_FLOAT)
	x_mov32_mi(b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_FLOAT);
}

/* Store a value from stack slot `d` (of type `ty`) into scalar var `vid`. */
static void
emit_mixed_store_var(struct psh_x64_buf *b, unsigned vid, int d, uint8_t ty,
		     unsigned char vk)
{
    int32_t voff = (int32_t)(vid * 16U);
    int32_t soff = mstk_off(d);
    if (vk == 1) {
	if (ty == JT_INT) {
	    x_mov_rm(b, R_RAX, R_RBP, soff + MNUM_OFF_U);
	    x_mov_mr(b, R_R13, voff + MNUM_OFF_U, R_RAX);
	} else if (ty == JT_FLOAT) {
	    x_movsd_xm(b, 0, R_RBP, soff + MNUM_OFF_U);
	    x_cvttsd2si_rx(b, R_RAX, 0);
	    x_mov_mr(b, R_R13, voff + MNUM_OFF_U, R_RAX);
	    x_mov_mr(b, R_RBP, soff + MNUM_OFF_U, R_RAX);
	    x_mov32_mi(b, R_RBP, soff + MNUM_OFF_TYPE, MN_INTEGER);
	} else {
	    size_t j_flt, j_done;
	    x_cmp32_mi(b, R_RBP, soff + MNUM_OFF_TYPE, MN_INTEGER);
	    j_flt = x_jcc_rel8(b, CC_NE);
	    x_mov_rm(b, R_RAX, R_RBP, soff + MNUM_OFF_U);
	    j_done = x_jmp_rel8(b);
	    x_patch_rel8(b, j_flt);
	    x_movsd_xm(b, 0, R_RBP, soff + MNUM_OFF_U);
	    x_cvttsd2si_rx(b, R_RAX, 0);
	    x_patch_rel8(b, j_done);
	    x_mov_mr(b, R_R13, voff + MNUM_OFF_U, R_RAX);
	    x_mov_mr(b, R_RBP, soff + MNUM_OFF_U, R_RAX);
	    x_mov32_mi(b, R_RBP, soff + MNUM_OFF_TYPE, MN_INTEGER);
	}
    } else {
	emit_mixed_load_double(b, 0, d, ty);
	x_movsd_mx(b, R_R13, voff + MNUM_OFF_U, 0);
	x_movsd_mx(b, R_RBP, soff + MNUM_OFF_U, 0);
	x_mov32_mi(b, R_RBP, soff + MNUM_OFF_TYPE, MN_FLOAT);
    }
}

psh_jit_lvm_mixed_fn
psh_jit_compile_lvm_mixed(const struct psh_jit_lvm_spec *spec)
{
    uint8_t code[PSH_X64_BUF_CAP];
    struct psh_x64_buf b;
    int8_t sp_at[PSH_JIT_MAX_OPS];
    uint8_t is_target[PSH_JIT_MAX_OPS];
    uint8_t ty_at[PSH_JIT_MAX_OPS][PSH_JIT_MAX_STK];
    int32_t lbl_off[PSH_JIT_MAX_OPS + 8];
    unsigned nops = spec->nops;
    const unsigned short *ops = spec->ops;
    const union mbc_const *consts = spec->consts;
    const unsigned char *vkind = spec->vkind;
    int lbl_exit_ok, lbl_exit_divzero, lbl_exit_intr, lbl_exit_err_rax;
    unsigned pc, i;
    const int32_t frame_bytes = 664; /* 5 pushes (40) + 664 = 704 -> 16B aligned */

    if (!psh_jit_is_enabled() || !vkind)
	return NULL;
    if (!psh_jit_analyze_lvm(ops, nops, sp_at, is_target))
	return NULL;
    if (!psh_jit_infer_mixed_types(spec, sp_at, ty_at))
	return NULL;

    b.data = code;
    b.len = 0;
    b.cap = sizeof(code);
    b.err = 0;
    b.nfixups = 0;

    lbl_exit_ok      = (int)nops + 0;
    lbl_exit_divzero = (int)nops + 1;
    lbl_exit_intr    = (int)nops + 2;
    lbl_exit_err_rax = (int)nops + 3;
    for (i = 0; i < nops + 8; i++)
	lbl_off[i] = -1;

    /* Prologue */
    x_endbr64(&b);
    x_push(&b, R_RBP);
    x_mov_rr(&b, R_RBP, R_RSP);
    x_push(&b, R_RBX);
    x_push(&b, R_R12);
    x_push(&b, R_R13);
    x_push(&b, R_R14);
    x_push(&b, R_R15);
    x_alu_ri(&b, 5, R_RSP, frame_bytes);

    x_mov_rr(&b, R_R12, R_RDI); /* r12 = ctx */
    x_mov_rm(&b, R_R13, R_R12, (int32_t)offsetof(struct psh_jit_mixed_ctx, regs));
    x_mov_rm(&b, R_R14, R_R12, (int32_t)offsetof(struct psh_jit_mixed_ctx, arr_views));
    x_mov32_mi(&b, R_RBP, -48, 0);    /* last_status */
    x_mov32_mi(&b, R_RBP, -56, 8192); /* tick */

    for (pc = 0; pc < nops && !b.err; pc++) {
	int sp;
	unsigned short ins;
	unsigned op, arg;

	lbl_off[pc] = (int32_t)b.len;
	if (sp_at[pc] < 0)
	    continue;
	sp = sp_at[pc];
	ins = ops[pc];
	op = ins >> 8;
	arg = ins & 0xffU;

	switch (op) {
	case MBC_HALT:
	    x_jmp_lbl(&b, lbl_exit_ok);
	    break;
	case MBC_PUSH_CONST:
	    x_mov_ri(&b, R_RAX, consts[arg].l);
	    x_mov_mr(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, R_RAX);
	    if (pc + 1 < nops && ty_at[pc + 1][sp] == JT_DYN)
		x_mov32_mi(&b, R_RBP, mstk_off(sp) + MNUM_OFF_TYPE, MN_INTEGER);
	    break;
	case MBC_PUSH_FCONST: {
	    uint64_t bits;
	    memcpy(&bits, &consts[arg].d, 8);
	    x_mov_ri(&b, R_RAX, (int64_t)bits);
	    x_mov_mr(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, R_RAX);
	    if (pc + 1 < nops && ty_at[pc + 1][sp] == JT_DYN)
		x_mov32_mi(&b, R_RBP, mstk_off(sp) + MNUM_OFF_TYPE, MN_FLOAT);
	    break;
	}
	case MBC_LOAD_VAR:
	    x_mov_rm(&b, R_RAX, R_R13, (int32_t)(arg * 16U + MNUM_OFF_U));
	    x_mov_mr(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, R_RAX);
	    if (pc + 1 < nops && ty_at[pc + 1][sp] == JT_DYN)
		x_mov32_mi(&b, R_RBP, mstk_off(sp) + MNUM_OFF_TYPE,
			   (vkind[arg] == 1) ? MN_INTEGER : MN_FLOAT);
	    break;
	case MBC_STORE_VAR:
	    emit_mixed_store_var(&b, arg, sp - 1, ty_at[pc][sp - 1], vkind[arg]);
	    break;
	case MBC_PREINC:
	case MBC_PREDEC:
	case MBC_POSTINC:
	case MBC_POSTDEC: {
	    int is_inc = (op == MBC_PREINC || op == MBC_POSTINC);
	    int is_pre = (op == MBC_PREINC || op == MBC_PREDEC);
	    int32_t voff = (int32_t)(arg * 16U + MNUM_OFF_U);
	    if (vkind[arg] == 1) {
		x_mov_rm(&b, R_RAX, R_R13, voff);
		if (!is_pre)
		    x_mov_mr(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, R_RAX);
		x_alu_ri(&b, is_inc ? 0 : 5, R_RAX, 1);
		x_mov_mr(&b, R_R13, voff, R_RAX);
		if (is_pre)
		    x_mov_mr(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][sp] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(sp) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else {
		uint64_t one_bits = 0x3ff0000000000000ULL;
		x_movsd_xm(&b, 0, R_R13, voff);
		if (!is_pre)
		    x_movsd_mx(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, 0);
		x_mov_ri(&b, R_RAX, (int64_t)one_bits);
		x_movq_xr(&b, 1, R_RAX);
		x_sse_op_xx(&b, is_inc ? 0x58 : 0x5c, 0, 1);
		x_movsd_mx(&b, R_R13, voff, 0);
		if (is_pre)
		    x_movsd_mx(&b, R_RBP, mstk_off(sp) + MNUM_OFF_U, 0);
		if (pc + 1 < nops && ty_at[pc + 1][sp] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(sp) + MNUM_OFF_TYPE, MN_FLOAT);
	    }
	    break;
	}
	case MBC_C_ADD:
	case MBC_C_SUB:
	case MBC_C_MUL:
	case MBC_C_DIV:
	case MBC_C_MOD: {
	    int d = sp - 1;
	    uint8_t rty = ty_at[pc][d];
	    unsigned char vk = vkind[arg];
	    int32_t voff = (int32_t)(arg * 16U);
	    if (vk == 1 && rty == JT_INT && op != MBC_C_DIV && op != MBC_C_MOD) {
		x_mov_rm(&b, R_RAX, R_R13, voff + MNUM_OFF_U);
		x_mov_rm(&b, R_RCX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		if (op == MBC_C_ADD) x_alu_rr(&b, 0x01, R_RAX, R_RCX);
		else if (op == MBC_C_SUB) x_alu_rr(&b, 0x29, R_RAX, R_RCX);
		else x_imul_rr(&b, R_RAX, R_RCX);
		x_mov_mr(&b, R_R13, voff + MNUM_OFF_U, R_RAX);
		x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][d] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else if (vk == 2 && op != MBC_C_MOD) {
		x_movsd_xm(&b, 0, R_R13, voff + MNUM_OFF_U);
		emit_mixed_load_double(&b, 1, d, rty);
		if (op == MBC_C_DIV) {
		    x_xorpd_xx(&b, 2, 2);
		    x_ucomisd_xx(&b, 1, 2);
		    size_t j_nz = x_jcc_rel8(&b, CC_NE);
		    size_t j_nan = x_jcc_rel8(&b, CC_P);
		    x_jmp_lbl(&b, lbl_exit_divzero);
		    x_patch_rel8(&b, j_nz);
		    x_patch_rel8(&b, j_nan);
		    x_sse_op_xx(&b, 0x5e, 0, 1);
		} else if (op == MBC_C_ADD) {
		    x_sse_op_xx(&b, 0x58, 0, 1);
		} else if (op == MBC_C_SUB) {
		    x_sse_op_xx(&b, 0x5c, 0, 1);
		} else {
		    x_sse_op_xx(&b, 0x59, 0, 1);
		}
		x_movsd_mx(&b, R_R13, voff + MNUM_OFF_U, 0);
		x_movsd_mx(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, 0);
		if (pc + 1 < nops && ty_at[pc + 1][d] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_FLOAT);
	    } else {
		unsigned bin_op = (op == MBC_C_ADD) ? MBC_ADD :
				  (op == MBC_C_SUB) ? MBC_SUB :
				  (op == MBC_C_MUL) ? MBC_MUL :
				  (op == MBC_C_DIV) ? MBC_DIV : MBC_MOD;
		emit_mixed_box_slot(&b, d, rty);
		x_mov_ri(&b, R_RDI, (int64_t)bin_op);
		x_lea_rm(&b, R_RSI, R_R13, voff);
		x_lea_rm(&b, R_RDX, R_RBP, mstk_off(d));
		x_lea_rm(&b, R_RCX, R_RBP, mstk_off(d));
		x_call_abs(&b, (void *)psh_jit_mixed_binop);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
		emit_mixed_store_var(&b, arg, d, JT_DYN, vk);
	    }
	    break;
	}
	case MBC_C_AND:
	case MBC_C_XOR:
	case MBC_C_OR:
	case MBC_C_SHL:
	case MBC_C_SHR: {
	    int d = sp - 1;
	    unsigned bin_op = (op == MBC_C_AND) ? MBC_AND :
			      (op == MBC_C_XOR) ? MBC_XOR :
			      (op == MBC_C_OR)  ? MBC_OR  :
			      (op == MBC_C_SHL) ? MBC_SHL : MBC_SHR;
	    emit_mixed_box_slot(&b, d, ty_at[pc][d]);
	    x_mov_ri(&b, R_RDI, (int64_t)bin_op);
	    x_lea_rm(&b, R_RSI, R_R13, (int32_t)(arg * 16U));
	    x_lea_rm(&b, R_RDX, R_RBP, mstk_off(d));
	    x_lea_rm(&b, R_RCX, R_RBP, mstk_off(d));
	    x_call_abs(&b, (void *)psh_jit_mixed_binop);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    emit_mixed_store_var(&b, arg, d, JT_INT, vkind[arg]);
	    break;
	}
	case MBC_NEG: {
	    int d = sp - 1;
	    uint8_t ty = ty_at[pc][d];
	    if (ty == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_neg_r(&b, R_RAX);
		x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
	    } else if (ty == JT_FLOAT) {
		uint64_t sign_bit = 0x8000000000000000ULL;
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_mov_ri(&b, R_RCX, (int64_t)sign_bit);
		x_alu_rr(&b, 0x31, R_RAX, R_RCX);
		x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
	    } else {
		x_mov_ri(&b, R_RDI, (int64_t)op);
		x_lea_rm(&b, R_RSI, R_RBP, mstk_off(d));
		x_lea_rm(&b, R_RDX, R_RBP, mstk_off(d));
		x_call_abs(&b, (void *)psh_jit_mixed_unary);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    }
	    break;
	}
	case MBC_NOT:
	case MBC_COMP:
	case MBC_TOBOOL: {
	    int d = sp - 1;
	    uint8_t ty = ty_at[pc][d];
	    if (ty == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		if (op == MBC_COMP) x_not_r(&b, R_RAX);
		else {
		    x_test_rr(&b, R_RAX, R_RAX);
		    x_setcc_zx(&b, (op == MBC_NOT) ? CC_E : CC_NE, R_RAX);
		}
		x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][d] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else {
		emit_mixed_box_slot(&b, d, ty);
		x_mov_ri(&b, R_RDI, (int64_t)op);
		x_lea_rm(&b, R_RSI, R_RBP, mstk_off(d));
		x_lea_rm(&b, R_RDX, R_RBP, mstk_off(d));
		x_call_abs(&b, (void *)psh_jit_mixed_unary);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    }
	    break;
	}
	case MBC_POP:
	    break;
	case MBC_ADD:
	case MBC_SUB:
	case MBC_MUL:
	case MBC_DIV: {
	    int da = sp - 2, db = sp - 1;
	    uint8_t ta = ty_at[pc][da], tb = ty_at[pc][db];
	    if (ta == JT_INT && tb == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(da) + MNUM_OFF_U);
		x_mov_rm(&b, R_RCX, R_RBP, mstk_off(db) + MNUM_OFF_U);
		if (op == MBC_ADD) x_alu_rr(&b, 0x01, R_RAX, R_RCX);
		else if (op == MBC_SUB) x_alu_rr(&b, 0x29, R_RAX, R_RCX);
		else if (op == MBC_MUL) x_imul_rr(&b, R_RAX, R_RCX);
		else {
		    size_t j_norm, j_done;
		    x_test_rr(&b, R_RCX, R_RCX);
		    x_jcc_lbl(&b, CC_E, lbl_exit_divzero);
		    x_alu_ri(&b, 7, R_RCX, -1);
		    j_norm = x_jcc_rel8(&b, CC_NE);
		    x_neg_r(&b, R_RAX);
		    j_done = x_jmp_rel8(&b);
		    x_patch_rel8(&b, j_norm);
		    x_cqo(&b);
		    x_idiv_r(&b, R_RCX);
		    x_patch_rel8(&b, j_done);
		}
		x_mov_mr(&b, R_RBP, mstk_off(da) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][da] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(da) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else if (ta == JT_FLOAT || tb == JT_FLOAT) {
		emit_mixed_load_double(&b, 0, da, ta);
		emit_mixed_load_double(&b, 1, db, tb);
		if (op == MBC_DIV) {
		    x_xorpd_xx(&b, 2, 2);
		    x_ucomisd_xx(&b, 1, 2);
		    size_t j_nz = x_jcc_rel8(&b, CC_NE);
		    size_t j_nan = x_jcc_rel8(&b, CC_P);
		    x_jmp_lbl(&b, lbl_exit_divzero);
		    x_patch_rel8(&b, j_nz);
		    x_patch_rel8(&b, j_nan);
		    x_sse_op_xx(&b, 0x5e, 0, 1);
		} else if (op == MBC_ADD) {
		    x_sse_op_xx(&b, 0x58, 0, 1);
		} else if (op == MBC_SUB) {
		    x_sse_op_xx(&b, 0x5c, 0, 1);
		} else {
		    x_sse_op_xx(&b, 0x59, 0, 1);
		}
		x_movsd_mx(&b, R_RBP, mstk_off(da) + MNUM_OFF_U, 0);
		if (pc + 1 < nops && ty_at[pc + 1][da] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(da) + MNUM_OFF_TYPE, MN_FLOAT);
	    } else {
		emit_mixed_box_slot(&b, da, ta);
		emit_mixed_box_slot(&b, db, tb);
		x_mov_ri(&b, R_RDI, (int64_t)op);
		x_lea_rm(&b, R_RSI, R_RBP, mstk_off(da));
		x_lea_rm(&b, R_RDX, R_RBP, mstk_off(db));
		x_lea_rm(&b, R_RCX, R_RBP, mstk_off(da));
		x_call_abs(&b, (void *)psh_jit_mixed_binop);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    }
	    break;
	}
	case MBC_MOD:
	case MBC_AND:
	case MBC_XOR:
	case MBC_OR:
	case MBC_SHL:
	case MBC_SHR:
	case MBC_DXOR:
	case MBC_POWER: {
	    int da = sp - 2, db = sp - 1;
	    uint8_t ta = ty_at[pc][da], tb = ty_at[pc][db];
	    if (ta == JT_INT && tb == JT_INT && op != MBC_POWER && op != MBC_DXOR) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(da) + MNUM_OFF_U);
		x_mov_rm(&b, R_RCX, R_RBP, mstk_off(db) + MNUM_OFF_U);
		if (op == MBC_MOD) {
		    size_t j_norm, j_done;
		    x_test_rr(&b, R_RCX, R_RCX);
		    x_jcc_lbl(&b, CC_E, lbl_exit_divzero);
		    x_alu_ri(&b, 7, R_RCX, -1);
		    j_norm = x_jcc_rel8(&b, CC_NE);
		    x_mov_ri(&b, R_RAX, 0);
		    j_done = x_jmp_rel8(&b);
		    x_patch_rel8(&b, j_norm);
		    x_cqo(&b);
		    x_idiv_r(&b, R_RCX);
		    x_mov_rr(&b, R_RAX, R_RDX);
		    x_patch_rel8(&b, j_done);
		} else if (op == MBC_AND) x_alu_rr(&b, 0x21, R_RAX, R_RCX);
		else if (op == MBC_XOR) x_alu_rr(&b, 0x31, R_RAX, R_RCX);
		else if (op == MBC_OR)  x_alu_rr(&b, 0x09, R_RAX, R_RCX);
		else if (op == MBC_SHL) x_shift_cl(&b, 4, R_RAX);
		else                    x_shift_cl(&b, 7, R_RAX);
		x_mov_mr(&b, R_RBP, mstk_off(da) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][da] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(da) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else {
		emit_mixed_box_slot(&b, da, ta);
		emit_mixed_box_slot(&b, db, tb);
		x_mov_ri(&b, R_RDI, (int64_t)op);
		x_lea_rm(&b, R_RSI, R_RBP, mstk_off(da));
		x_lea_rm(&b, R_RDX, R_RBP, mstk_off(db));
		x_lea_rm(&b, R_RCX, R_RBP, mstk_off(da));
		x_call_abs(&b, (void *)psh_jit_mixed_binop);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    }
	    break;
	}
	case MBC_LES:
	case MBC_LEQ:
	case MBC_GRE:
	case MBC_GEQ:
	case MBC_DEQ:
	case MBC_NEQ: {
	    int da = sp - 2, db = sp - 1;
	    uint8_t ta = ty_at[pc][da], tb = ty_at[pc][db];
	    if (ta == JT_INT && tb == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(da) + MNUM_OFF_U);
		x_mov_rm(&b, R_RCX, R_RBP, mstk_off(db) + MNUM_OFF_U);
		x_alu_rr(&b, 0x39, R_RAX, R_RCX);
		x_setcc_zx(&b, cmp_op_to_cc(op, 0), R_RAX);
		x_mov_mr(&b, R_RBP, mstk_off(da) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][da] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(da) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else if (ta == JT_FLOAT || tb == JT_FLOAT) {
		emit_mixed_load_double(&b, 0, da, ta);
		emit_mixed_load_double(&b, 1, db, tb);
		if (op == MBC_GRE) {
		    x_ucomisd_xx(&b, 0, 1);
		    x_setcc_zx(&b, CC_A, R_RAX);
		} else if (op == MBC_GEQ) {
		    x_ucomisd_xx(&b, 0, 1);
		    x_setcc_zx(&b, CC_AE, R_RAX);
		} else if (op == MBC_LES) {
		    x_ucomisd_xx(&b, 1, 0);
		    x_setcc_zx(&b, CC_A, R_RAX);
		} else if (op == MBC_LEQ) {
		    x_ucomisd_xx(&b, 1, 0);
		    x_setcc_zx(&b, CC_AE, R_RAX);
		} else if (op == MBC_DEQ) {
		    x_ucomisd_xx(&b, 0, 1);
		    x_setcc_zx(&b, CC_E, R_RAX);
		    x_setcc_zx(&b, CC_NP, R_RCX);
		    x_alu_rr(&b, 0x21, R_RAX, R_RCX);
		} else {
		    x_ucomisd_xx(&b, 0, 1);
		    x_setcc_zx(&b, CC_NE, R_RAX);
		    x_setcc_zx(&b, CC_P, R_RCX);
		    x_alu_rr(&b, 0x09, R_RAX, R_RCX);
		}
		x_mov_mr(&b, R_RBP, mstk_off(da) + MNUM_OFF_U, R_RAX);
		if (pc + 1 < nops && ty_at[pc + 1][da] == JT_DYN)
		    x_mov32_mi(&b, R_RBP, mstk_off(da) + MNUM_OFF_TYPE, MN_INTEGER);
	    } else {
		emit_mixed_box_slot(&b, da, ta);
		emit_mixed_box_slot(&b, db, tb);
		x_mov_ri(&b, R_RDI, (int64_t)op);
		x_lea_rm(&b, R_RSI, R_RBP, mstk_off(da));
		x_lea_rm(&b, R_RDX, R_RBP, mstk_off(db));
		x_lea_rm(&b, R_RCX, R_RBP, mstk_off(da));
		x_call_abs(&b, (void *)psh_jit_mixed_binop);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    }
	    break;
	}
	case MBC_LOAD_ARR: {
	    int d = sp - 1;
	    uint8_t ity = ty_at[pc][d];
	    int32_t av_off = (int32_t)(arg * sizeof(struct psh_num_arr_view));
	    size_t j_slow1, j_slow2, j_slow3, j_slow4, j_done;
	    int has_slow1 = 0;

	    emit_mixed_box_slot(&b, d, ity);
	    if (ity != JT_INT) {
		x_cmp32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		j_slow1 = x_jcc_rel32(&b, CC_NE);
		has_slow1 = 1;
	    }
	    x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U); /* idx1 */
	    x_alu_ri(&b, 5, R_RAX, 1);                            /* pos = idx1 - 1 */
	    x_mov_rm(&b, R_RCX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, len));
	    x_alu_rr(&b, 0x39, R_RAX, R_RCX);                     /* unsigned cmp pos, len */
	    j_slow2 = x_jcc_rel32(&b, CC_AE);
	    x_mov_rm(&b, R_RDX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, tags));
	    x_movzx_rm8_sib(&b, R_RCX, R_RDX, R_RAX);             /* ecx = tags[pos] */
	    x_test_rr(&b, R_RCX, R_RCX);
	    j_slow3 = x_jcc_rel32(&b, CC_E);
	    x_alu_ri(&b, 7, R_RCX, 3);
	    j_slow4 = x_jcc_rel32(&b, CC_E);
	    /* Cache hit! Load 16-byte mnumber from vals[pos] */
	    x_mov_rm(&b, R_RDX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, vals));
	    x_shift_imm(&b, 4, R_RAX, 4);                         /* pos * 16 */
	    x_alu_rr(&b, 0x01, R_RDX, R_RAX);
	    x_mov_rm(&b, R_R8, R_RDX, MNUM_OFF_U);
	    x_mov32_rm(&b, R_RCX, R_RDX, MNUM_OFF_TYPE);
	    x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_R8);
	    x_mov32_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, R_RCX);
	    j_done = x_jmp_rel32(&b);

	    if (has_slow1) x_patch_rel32(&b, j_slow1);
	    x_patch_rel32(&b, j_slow2);
	    x_patch_rel32(&b, j_slow3);
	    x_patch_rel32(&b, j_slow4);
	    x_mov_rr(&b, R_RDI, R_R12);
	    x_mov_ri(&b, R_RSI, (int64_t)arg);
	    x_lea_rm(&b, R_RDX, R_RBP, mstk_off(d));
	    x_lea_rm(&b, R_RCX, R_RBP, mstk_off(d));
	    x_call_abs(&b, (void *)psh_jit_mixed_load_arr_slow);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    x_patch_rel32(&b, j_done);
	    break;
	}
	case MBC_STORE_ARR: {
	    int di = sp - 2, dv = sp - 1;
	    uint8_t ity = ty_at[pc][di], vty = ty_at[pc][dv];
	    int32_t av_off = (int32_t)(arg * sizeof(struct psh_num_arr_view));
	    size_t j_slow1, j_slow2, j_skip_lo, j_skip_hi, j_done;
	    int has_slow1 = 0;

	    emit_mixed_box_slot(&b, di, ity);
	    emit_mixed_box_slot(&b, dv, vty);
	    if (ity != JT_INT) {
		x_cmp32_mi(&b, R_RBP, mstk_off(di) + MNUM_OFF_TYPE, MN_INTEGER);
		j_slow1 = x_jcc_rel32(&b, CC_NE);
		has_slow1 = 1;
	    }
	    x_mov_rm(&b, R_RAX, R_RBP, mstk_off(di) + MNUM_OFF_U);
	    x_alu_ri(&b, 5, R_RAX, 1); /* pos = idx - 1 */
	    x_mov_rm(&b, R_RCX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, len));
	    x_alu_rr(&b, 0x39, R_RAX, R_RCX);
	    j_slow2 = x_jcc_rel32(&b, CC_AE);
	    /* Fast in-bounds write */
	    x_mov_rm(&b, R_RDX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, tags));
	    x_mov8_mi_sib(&b, R_RDX, R_RAX, 2); /* tags[pos] = 2 (dirty) */
	    x_mov_rm(&b, R_RDX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, vals));
	    x_mov_rr(&b, R_R9, R_RAX);
	    x_shift_imm(&b, 4, R_R9, 4);
	    x_alu_rr(&b, 0x01, R_RDX, R_R9);
	    x_mov_rm(&b, R_R8, R_RBP, mstk_off(dv) + MNUM_OFF_U);
	    x_mov32_rm(&b, R_RCX, R_RBP, mstk_off(dv) + MNUM_OFF_TYPE);
	    x_mov_mr(&b, R_RDX, MNUM_OFF_U, R_R8);
	    x_mov32_mr(&b, R_RDX, MNUM_OFF_TYPE, R_RCX);
	    /* Update dirty_lo / dirty_hi */
	    x_mov_rm(&b, R_RDX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, dirty_lo));
	    x_mov_rm(&b, R_R9, R_RDX, 0);
	    x_alu_rr(&b, 0x39, R_RAX, R_R9);
	    j_skip_lo = x_jcc_rel8(&b, CC_AE);
	    x_mov_mr(&b, R_RDX, 0, R_RAX);
	    x_patch_rel8(&b, j_skip_lo);
	    x_alu_ri(&b, 0, R_RAX, 1); /* pos + 1 */
	    x_mov_rm(&b, R_RDX, R_R14, av_off + (int32_t)offsetof(struct psh_num_arr_view, dirty_hi));
	    x_mov_rm(&b, R_R9, R_RDX, 0);
	    x_alu_rr(&b, 0x39, R_RAX, R_R9);
	    j_skip_hi = x_jcc_rel8(&b, CC_BE);
	    x_mov_mr(&b, R_RDX, 0, R_RAX);
	    x_patch_rel8(&b, j_skip_hi);
	    /* Result on stack = val */
	    x_mov_mr(&b, R_RBP, mstk_off(di) + MNUM_OFF_U, R_R8);
	    x_mov32_mr(&b, R_RBP, mstk_off(di) + MNUM_OFF_TYPE, R_RCX);
	    j_done = x_jmp_rel32(&b);

	    if (has_slow1) x_patch_rel32(&b, j_slow1);
	    x_patch_rel32(&b, j_slow2);
	    x_mov_rr(&b, R_RDI, R_R12);
	    x_mov_ri(&b, R_RSI, (int64_t)arg);
	    x_lea_rm(&b, R_RDX, R_RBP, mstk_off(di));
	    x_lea_rm(&b, R_RCX, R_RBP, mstk_off(dv));
	    x_call_abs(&b, (void *)psh_jit_mixed_store_arr_slow);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    x_mov_rm(&b, R_R8, R_RBP, mstk_off(dv) + MNUM_OFF_U);
	    x_mov32_rm(&b, R_RCX, R_RBP, mstk_off(dv) + MNUM_OFF_TYPE);
	    x_mov_mr(&b, R_RBP, mstk_off(di) + MNUM_OFF_U, R_R8);
	    x_mov32_mr(&b, R_RBP, mstk_off(di) + MNUM_OFF_TYPE, R_RCX);
	    x_patch_rel32(&b, j_done);
	    break;
	}
	case MBC_PREINC_ARR:
	case MBC_PREDEC_ARR:
	case MBC_POSTINC_ARR:
	case MBC_POSTDEC_ARR: {
	    int d = sp - 1;
	    emit_mixed_box_slot(&b, d, ty_at[pc][d]);
	    x_mov_rr(&b, R_RDI, R_R12);
	    x_mov_ri(&b, R_RSI, (int64_t)op);
	    x_mov_ri(&b, R_RDX, (int64_t)arg);
	    x_lea_rm(&b, R_RCX, R_RBP, mstk_off(d));
	    x_mov_ri(&b, R_R8, 0);
	    x_lea_rm(&b, R_R9, R_RBP, mstk_off(d));
	    x_call_abs(&b, (void *)psh_jit_mixed_arr_rmw);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    break;
	}
	case MBC_C_ADD_ARR:
	case MBC_C_SUB_ARR:
	case MBC_C_MUL_ARR:
	case MBC_C_DIV_ARR:
	case MBC_C_MOD_ARR: {
	    int di = sp - 2, dv = sp - 1;
	    emit_mixed_box_slot(&b, di, ty_at[pc][di]);
	    emit_mixed_box_slot(&b, dv, ty_at[pc][dv]);
	    x_mov_rr(&b, R_RDI, R_R12);
	    x_mov_ri(&b, R_RSI, (int64_t)op);
	    x_mov_ri(&b, R_RDX, (int64_t)arg);
	    x_lea_rm(&b, R_RCX, R_RBP, mstk_off(di));
	    x_lea_rm(&b, R_R8, R_RBP, mstk_off(dv));
	    x_lea_rm(&b, R_R9, R_RBP, mstk_off(di));
	    x_call_abs(&b, (void *)psh_jit_mixed_arr_rmw);
	    x_test_rr(&b, R_RAX, R_RAX);
	    x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    break;
	}
	case MBC_CALL_FUNC: {
	    unsigned fid = arg >> 2;
	    int argc = (int)(arg & 3U);
	    int base_d = sp - argc;
	    const char *fname = spec->var_buf + spec->var_off[fid];
	    MathFunc mf = spec->funcs ? spec->funcs[fid] : NULL;
	    int is_std_mf = (mf && mf->module &&
			     strcmp(mf->module, "zsh/mathfunc") == 0);

	    /* Fast inline SSE2 intrinsics for abs(x) and sqrt(x) from zsh/mathfunc */
	    if (is_std_mf && argc == 1 && strcmp(fname, "abs") == 0 &&
		ty_at[pc][base_d] == JT_FLOAT) {
		uint64_t absmask = 0x7fffffffffffffffULL;
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(base_d) + MNUM_OFF_U);
		x_mov_ri(&b, R_RCX, (int64_t)absmask);
		x_alu_rr(&b, 0x21, R_RAX, R_RCX);
		x_mov_mr(&b, R_RBP, mstk_off(base_d) + MNUM_OFF_U, R_RAX);
		x_mov32_mi(&b, R_RBP, mstk_off(base_d) + MNUM_OFF_TYPE, MN_FLOAT);
		break;
	    }
	    if (is_std_mf && argc == 1 && strcmp(fname, "sqrt") == 0 &&
		ty_at[pc][base_d] == JT_FLOAT) {
		size_t j_slow1, j_slow2, j_done;
		x_movsd_xm(&b, 0, R_RBP, mstk_off(base_d) + MNUM_OFF_U);
		x_xorpd_xx(&b, 1, 1);
		x_ucomisd_xx(&b, 0, 1);
		j_slow1 = x_jcc_rel8(&b, CC_B);
		j_slow2 = x_jcc_rel8(&b, CC_P);
		x_sse_op_xx(&b, 0x51, 0, 0); /* sqrtsd xmm0, xmm0 */
		x_movsd_mx(&b, R_RBP, mstk_off(base_d) + MNUM_OFF_U, 0);
		x_mov32_mi(&b, R_RBP, mstk_off(base_d) + MNUM_OFF_TYPE, MN_FLOAT);
		j_done = x_jmp_rel8(&b);
		x_patch_rel8(&b, j_slow1);
		x_patch_rel8(&b, j_slow2);
		x_mov32_mi(&b, R_RBP, mstk_off(base_d) + MNUM_OFF_TYPE, MN_FLOAT);
		x_mov_rr(&b, R_RDI, R_R12);
		x_mov_ri(&b, R_RSI, (int64_t)fid);
		x_mov_ri(&b, R_RDX, 1);
		x_lea_rm(&b, R_RCX, R_RBP, mstk_off(base_d));
		x_lea_rm(&b, R_R8, R_RBP, mstk_off(base_d));
		x_call_abs(&b, (void *)psh_jit_mixed_call_func);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
		x_patch_rel8(&b, j_done);
		break;
	    }

	    {
		int k;
		for (k = 0; k < argc; k++)
		    emit_mixed_box_slot(&b, base_d + k, ty_at[pc][base_d + k]);
		if (argc == 1) {
		    x_lea_rm(&b, R_RCX, R_RBP, mstk_off(base_d));
		} else {
		    /* Copy args into ascending [rbp - 656 + 16*k] */
		    for (k = 0; k < argc; k++) {
			x_mov_rm(&b, R_RDX, R_RBP, mstk_off(base_d + k) + MNUM_OFF_U);
			x_mov32_rm(&b, R_RAX, R_RBP, mstk_off(base_d + k) + MNUM_OFF_TYPE);
			x_mov_mr(&b, R_RBP, -656 + k * 16 + MNUM_OFF_U, R_RDX);
			x_mov32_mr(&b, R_RBP, -656 + k * 16 + MNUM_OFF_TYPE, R_RAX);
		    }
		    x_lea_rm(&b, R_RCX, R_RBP, -656);
		}
		x_mov_rr(&b, R_RDI, R_R12);
		x_mov_ri(&b, R_RSI, (int64_t)fid);
		x_mov_ri(&b, R_RDX, (int64_t)argc);
		x_lea_rm(&b, R_R8, R_RBP, mstk_off(base_d));
		x_call_abs(&b, (void *)psh_jit_mixed_call_func);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
	    }
	    break;
	}
	case MBC_JZ_KEEP:
	case MBC_JNZ_ONE: {
	    int d = sp - 1;
	    uint8_t ty = ty_at[pc][d];
	    if (ty == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_test_rr(&b, R_RAX, R_RAX);
		if (op == MBC_JZ_KEEP) {
		    size_t j_nz = x_jcc_rel8(&b, CC_NE);
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		    x_jmp_lbl(&b, (int)arg);
		    x_patch_rel8(&b, j_nz);
		} else {
		    size_t j_z = x_jcc_rel8(&b, CC_E);
		    x_mov_ri(&b, R_RAX, 1);
		    x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		    x_jmp_lbl(&b, (int)arg);
		    x_patch_rel8(&b, j_z);
		}
	    } else {
		size_t j_skip;
		emit_mixed_box_slot(&b, d, ty);
		x_lea_rm(&b, R_RDI, R_RBP, mstk_off(d));
		x_lea_rm(&b, R_RSI, R_RBP, -64);
		x_call_abs(&b, (void *)psh_jit_mixed_truthy);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_err_rax);
		x_cmp32_mi(&b, R_RBP, -64, 0);
		if (op == MBC_JZ_KEEP) {
		    j_skip = x_jcc_rel8(&b, CC_NE);
		    x_mov_ri(&b, R_RAX, 0);
		    x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		    x_jmp_lbl(&b, (int)arg);
		    x_patch_rel8(&b, j_skip);
		} else {
		    j_skip = x_jcc_rel8(&b, CC_E);
		    x_mov_ri(&b, R_RAX, 1);
		    x_mov_mr(&b, R_RBP, mstk_off(d) + MNUM_OFF_U, R_RAX);
		    x_mov32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		    x_jmp_lbl(&b, (int)arg);
		    x_patch_rel8(&b, j_skip);
		}
	    }
	    break;
	}
	case MBC_JZ_POP:
	case LVM_JNZ_POP: {
	    int d = sp - 1;
	    uint8_t ty = ty_at[pc][d];
	    int want_nz = (op == LVM_JNZ_POP);
	    if (ty == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, want_nz ? CC_NE : CC_E, (int)arg);
	    } else if (ty == JT_FLOAT) {
		x_movsd_xm(&b, 0, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_xorpd_xx(&b, 1, 1);
		x_ucomisd_xx(&b, 0, 1);
		if (want_nz) {
		    x_jcc_lbl(&b, CC_NE, (int)arg);
		    x_jcc_lbl(&b, CC_P, (int)arg);
		} else {
		    size_t j_nan = x_jcc_rel8(&b, CC_P);
		    x_jcc_lbl(&b, CC_E, (int)arg);
		    x_patch_rel8(&b, j_nan);
		}
	    } else {
		size_t j_flt, j_chk_end;
		x_cmp32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		j_flt = x_jcc_rel8(&b, CC_NE);
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, want_nz ? CC_NE : CC_E, (int)arg);
		j_chk_end = x_jmp_rel8(&b);
		x_patch_rel8(&b, j_flt);
		x_movsd_xm(&b, 0, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_xorpd_xx(&b, 1, 1);
		x_ucomisd_xx(&b, 0, 1);
		if (want_nz) {
		    x_jcc_lbl(&b, CC_NE, (int)arg);
		    x_jcc_lbl(&b, CC_P, (int)arg);
		} else {
		    size_t j_nan = x_jcc_rel8(&b, CC_P);
		    x_jcc_lbl(&b, CC_E, (int)arg);
		    x_patch_rel8(&b, j_nan);
		}
		x_patch_rel8(&b, j_chk_end);
	    }
	    break;
	}
	case MBC_JMP:
	    if (arg <= pc) {
		size_t j_fast;
		x_sub32_mi(&b, R_RBP, -56, 1);
		j_fast = x_jcc_rel8(&b, CC_NE);
		x_mov32_mi(&b, R_RBP, -56, 8192);
		x_call_abs(&b, (void *)psh_jit_poll_interrupt);
		x_test_rr(&b, R_RAX, R_RAX);
		x_jcc_lbl(&b, CC_NE, lbl_exit_intr);
		x_patch_rel8(&b, j_fast);
	    }
	    x_jmp_lbl(&b, (int)arg);
	    break;
	case LVM_SET_STATUS: {
	    int d = sp - 1;
	    uint8_t ty = ty_at[pc][d];
	    if (ty == JT_INT) {
		x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_test_rr(&b, R_RAX, R_RAX);
		x_setcc_zx(&b, CC_E, R_RAX);
		x_mov32_mr(&b, R_RBP, -48, R_RAX);
	    } else {
		size_t j_flt, j_end;
		if (ty == JT_DYN) {
		    x_cmp32_mi(&b, R_RBP, mstk_off(d) + MNUM_OFF_TYPE, MN_INTEGER);
		    j_flt = x_jcc_rel8(&b, CC_NE);
		    x_mov_rm(&b, R_RAX, R_RBP, mstk_off(d) + MNUM_OFF_U);
		    x_test_rr(&b, R_RAX, R_RAX);
		    x_setcc_zx(&b, CC_E, R_RAX);
		    x_mov32_mr(&b, R_RBP, -48, R_RAX);
		    j_end = x_jmp_rel8(&b);
		    x_patch_rel8(&b, j_flt);
		}
		x_movsd_xm(&b, 0, R_RBP, mstk_off(d) + MNUM_OFF_U);
		x_xorpd_xx(&b, 1, 1);
		x_ucomisd_xx(&b, 0, 1);
		x_setcc_zx(&b, CC_E, R_RAX);
		x_setcc_zx(&b, CC_NP, R_RCX);
		x_alu_rr(&b, 0x21, R_RAX, R_RCX);
		x_mov32_mr(&b, R_RBP, -48, R_RAX);
		if (ty == JT_DYN)
		    x_patch_rel8(&b, j_end);
	    }
	    break;
	}
	case LVM_SET_LIT_STATUS:
	    x_mov32_mi(&b, R_RBP, -48, (int32_t)arg);
	    break;
	default:
	    return NULL;
	}
    }

    /* Exit blocks */
    lbl_off[lbl_exit_ok] = (int32_t)b.len;
    x_mov32_rm(&b, R_RCX, R_RBP, -48);
    x_mov32_mr(&b, R_R12, (int32_t)offsetof(struct psh_jit_mixed_ctx, last_status), R_RCX);
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_OK);
    x_alu_ri(&b, 0, R_RSP, frame_bytes);
    x_pop(&b, R_R15); x_pop(&b, R_R14); x_pop(&b, R_R13);
    x_pop(&b, R_R12); x_pop(&b, R_RBX); x_pop(&b, R_RBP);
    x_ret(&b);

    lbl_off[lbl_exit_divzero] = (int32_t)b.len;
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_DIVZERO);
    x_jmp_lbl(&b, lbl_exit_err_rax);

    lbl_off[lbl_exit_intr] = (int32_t)b.len;
    x_mov32_rm(&b, R_RCX, R_RBP, -48);
    x_mov32_mr(&b, R_R12, (int32_t)offsetof(struct psh_jit_mixed_ctx, last_status), R_RCX);
    x_mov_ri(&b, R_RAX, PSH_JIT_RET_INTR);
    x_jmp_lbl(&b, lbl_exit_err_rax);

    lbl_off[lbl_exit_err_rax] = (int32_t)b.len;
    x_alu_ri(&b, 0, R_RSP, frame_bytes);
    x_pop(&b, R_R15); x_pop(&b, R_R14); x_pop(&b, R_R13);
    x_pop(&b, R_R12); x_pop(&b, R_RBX); x_pop(&b, R_RBP);
    x_ret(&b);

    if (b.err || !x_resolve_fixups(&b, lbl_off, nops + 8))
	return NULL;
    return (psh_jit_lvm_mixed_fn)psh_jit_publish(b.data, b.len);
}

#else /* !PSH_HAVE_X64_JIT */

int
psh_jit_is_enabled_ext(void)
{
    return 0;
}

void *
psh_jit_publish_code(UNUSED(const unsigned char *code), UNUSED(size_t len))
{
    return NULL;
}

psh_jit_lvm_int_fn
psh_jit_compile_lvm_int(UNUSED(const struct psh_jit_lvm_spec *spec))
{
    return NULL;
}

psh_jit_lvm_mixed_fn
psh_jit_compile_lvm_mixed(UNUSED(const struct psh_jit_lvm_spec *spec))
{
    return NULL;
}

#endif /* PSH_HAVE_X64_JIT */
