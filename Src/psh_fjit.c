/*
 * psh_fjit.c - Whole-Function Super-IR + Native x86-64 W^X JIT for psh
 *
 * Strictly libc-only, W^X compliant via psh_jit_publish_code(), CET/IBT ready
 * (endbr64 entry), sound dynamic-scoping escape analysis, and seamless
 * cold-branch bridge back into Zsh's execlist().
 */

#include "zsh.mdh"
#include "psh_jit.h"
#include "psh_fjit.h"

#if PSH_HAVE_X64_JIT

#include "psh_x64.h"
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>

/* Signal-safe libc allocator wrappers: Zsh delivers SIGCHLD via zhandler()
 * which may call zalloc()/zfree() inside the signal handler whenever
 * queueing_enabled == 0. Every libc heap op in the JIT must queue signals! */
static inline void *fj_malloc(size_t n) {
    void *p; queue_signals(); p = malloc(n); unqueue_signals(); return p;
}
static inline void *fj_calloc(size_t nm, size_t sz) {
    void *p; queue_signals(); p = calloc(nm, sz); unqueue_signals(); return p;
}
static inline void *fj_realloc(void *ptr, size_t n) {
    void *p; queue_signals(); p = realloc(ptr, n); unqueue_signals(); return p;
}
static inline void fj_free(void *ptr) {
    if (!ptr) return; queue_signals(); free(ptr); unqueue_signals();
}
static inline char *fj_strdup(const char *s) {
    char *p; queue_signals(); p = strdup(s); unqueue_signals(); return p;
}
#define malloc(n)      fj_malloc(n)
#define calloc(nm, sz) fj_calloc((nm), (sz))
#define realloc(p, n)  fj_realloc((p), (n))
#define free(p)        fj_free(p)
#define strdup(s)      fj_strdup(s)

/* =========================================================================
 * Compile-time struct layout guards
 * ========================================================================= */

_Static_assert(sizeof(mnumber) == 16, "psh_fjit assumes sizeof(mnumber) == 16");
_Static_assert(offsetof(mnumber, u) == 0, "psh_fjit assumes mnumber.u at 0");
_Static_assert(offsetof(mnumber, type) == 8, "psh_fjit assumes mnumber.type at 8");

#define FJ_MNUM_OFF_U     0
#define FJ_MNUM_OFF_TYPE  8

/* =========================================================================
 * External Zsh / psh declarations not always in auto .pro headers
 * ========================================================================= */

extern unsigned long psh_eprog_gen;
extern unsigned long psh_cmdtab_gen;
extern unsigned long psh_param_struct_gen;
extern int psh_any_traced_funcs;

/* =========================================================================
 * Limits & Constants
 * ========================================================================= */

#define FJ_CACHE_SIZE     512
#define FJ_MAX_DEPTH      32
#define FJ_MAX_INTS       48
#define FJ_MAX_FLTS       32
#define FJ_MAX_STRS       24
#define FJ_MAX_ARRS       8
#define FJ_MAX_GPMS       48
#define FJ_MAX_GAVS       16
#define FJ_MAX_TINTS      32
#define FJ_MAX_ITERS      8
#define FJ_SSO_CAP        64

#define FJ_MAX_INS        4096
#define FJ_MAX_LABELS     1024
#define FJ_MAX_LITS       256
#define FJ_MAX_SVALS      384
#define FJ_MAX_BMAPS      64
#define FJ_MAX_TMPLS      32
#define FJ_MAX_TMPL_PARTS 24
#define FJ_MAX_CALLSITES  48
#define FJ_MAX_CALL_ARGS  16
#define FJ_MAX_COLDSITES  32
#define FJ_MAX_MFUNCS     24
#define FJ_MAX_REFNAMES   96
#define FJ_MAX_LOCALS     96
#define FJ_MAX_FOR_LIST   16

#define FJ_X64_CAP        65536
#define FJ_VSTK_DEPTH     16

/* =========================================================================
 * Runtime String & Array Containers
 * ========================================================================= */

struct fj_str {
    char *ptr;
    size_t len;
    size_t cap;
    zlong clen_cache;
    signed char clen_nomb; /* -1 = uncached, 0 = mb, 1 = nomb */
    unsigned char ascii; /* 1 = plain 0x01..0x7F (no Meta, no high bytes) */
    unsigned char borrowed; /* 1 = non-owning read-only view (cap == 0, COW on write) */
    char inline_buf[FJ_SSO_CAP];
};

enum {
    FJ_ARR_VEC      = 0,
    FJ_ARR_CHAR_ASC = 1, /* 1 byte per char in src_copy */
    FJ_ARR_CHAR_MB  = 2  /* UTF-8/meta offsets[0..len] in src_copy */
};

struct fj_arr {
    int kind;
    size_t len;
    size_t cap;
    struct fj_str *elems;
    char *src_copy;
    size_t src_len;
    uint32_t *offs;
};

struct fj_for_iter {
    int kind;   /* 0=pparams, 1=larr, 2=garr, 3=static_list */
    size_t idx;
    size_t count;
    int src_slot;
    int list_idx; /* index into fn->forlists */
    char **garr_snap;
    char **garr_borrowed;
    size_t garr_len;
    /* Inline evaluated list values for `for next in $((...)) ...` */
    int nvals;
    struct fj_str vals[FJ_MAX_FOR_LIST];
};

/* =========================================================================
 * Compile-time Value / Pattern / Template / Callsite / Coldsite Descriptors
 * ========================================================================= */

enum fj_lkind {
    LK_INT = 0,
    LK_FLT = 1,
    LK_STR = 2,
    LK_ARR = 3
};

struct fj_local_meta {
    char *name;
    size_t nlen;
    unsigned hv;
    uint8_t kind;
    uint8_t slot;
    uint8_t fprec; /* for LK_FLT: PM_FFLOAT base (default 10) */
    uint8_t is_cond;
    uint8_t cond_ended;
};

struct fj_gpm_meta {
    char *name;
    size_t nlen;
    unsigned hv;
    uint8_t is_arr;
    uint8_t is_assoc;
    uint8_t is_written;
};

enum fj_sval_kind {
    SV_LIT = 0,           /* lit_idx */
    SV_LSTR,              /* slot */
    SV_LINT,              /* slot */
    SV_LFLT,              /* slot */
    SV_GVAR,              /* gpm_idx */
    SV_ARG,               /* idx1 (1-based) */
    SV_ARG_DEF,           /* idx1, def_sval */
    SV_VAR_DEF,           /* inner_sval, def_sval: ${var:-def} */
    SV_SLEN,              /* inner_sval (${#v}) */
    SV_MLEN,              /* inner_sval (${(m)#v}) */
    SV_LARR_LEN,          /* arr_slot */
    SV_GARR_LEN,          /* gpm_idx */
    SV_ARGC,              /* $# */
    SV_TINT,              /* tint_idx (pre-evaluated $((...)) int) */
    SV_TFLT,              /* tflt_idx (pre-evaluated $((...)) float) */
    SV_TNUM,              /* tnum_idx (pre-evaluated $((...)) mnumber) */
    SV_STR_INDEX,         /* base_sval, tint_idx (1-based char/byte) */
    SV_STR_SLICE,         /* base_sval, tint_lo, tint_hi */
    SV_LARR_ELEM,         /* arr_slot, tint_idx */
    SV_GARR_ELEM,         /* gpm_idx, tint_idx */
    SV_LARR_JOIN,         /* arr_slot, has_range, tint_lo, tint_hi */
    SV_GARR_JOIN,         /* gpm_idx, has_range, tint_lo, tint_hi */
    SV_TRIM_LSPACE,       /* inner_sval: ${v##[[:space:]]#} */
    SV_TRIM_RSPACE,       /* inner_sval: ${v%%[[:space:]]#} */
    SV_STRIP_PREFIX_LIT,  /* inner_sval, lit_idx: ${v#lit} */
    SV_STRIP_SUFFIX_LIT,  /* inner_sval, lit_idx: ${v%lit} */
    SV_STRIP_PREFIX_STAR_LIT,      /* inner_sval, lit_idx: ${v#*lit} */
    SV_STRIP_PREFIX_STAR_LIT_LONG, /* inner_sval, lit_idx: ${v##*lit} */
    SV_STRIP_SUFFIX_LIT_STAR,      /* inner_sval, lit_idx: ${v%lit*} */
    SV_STRIP_SUFFIX_LIT_STAR_LONG, /* inner_sval, lit_idx: ${v%%lit*} */
    SV_STRIP_SUFFIX_SP,   /* inner_sval: ${v%[[:space:]]*} */
    SV_REPL_LIT,          /* inner_sval, sep_lit, repl_lit: ${(pj:r:)${(@ps:s:)v}} */
    SV_ASSOC_GET_I2,      /* gpm_idx, tx_tint, ty_tint */
    SV_ASSOC_GET_S,       /* gpm_idx, key_sval */
    SV_GARR_REVSEARCH_BM, /* gpm_idx, start_tint, bmap_idx: ${arr[(ib:pos:)pat]} */
    SV_TMPL               /* tmpl_idx */
};

struct fj_sval {
    uint8_t kind;
    uint8_t flags;
    int16_t a;
    int16_t b;
    int16_t c;
};

enum fj_bmap_kind {
    BM_SINGLE_CLASS = 0,  /* [class] or [^class] - matches 1 char/byte */
    BM_ANY_IN       = 1,  /* *[class]* */
    BM_ANY_NOT      = 2,  /* *[^class]* */
    BM_BYTE         = 3,  /* *<single byte>* */
    BM_PREFIX       = 4,  /* lit* */
    BM_SUFFIX       = 5,  /* *lit */
    BM_WILDCARD     = 6,  /* * */
    BM_ALT_LITS     = 7,  /* (a|b|...) */
    BM_SPACE_CHAR   = 8   /* [[:space:]] single char */
};

struct fj_bmap {
    uint8_t kind;
    uint8_t negated;
    uint8_t is_print_ascii; /* 0x20..0x7E */
    uint8_t match_byte;
    uint64_t bits[4];       /* 256-bit byte membership bitmap */
    int16_t lit_idx;        /* for PREFIX / SUFFIX */
    int16_t n_alts;
    int16_t alt_lits[8];    /* for ALT_LITS */
};

struct fj_tmpl {
    int nparts;
    int16_t parts[FJ_MAX_TMPL_PARTS]; /* sval indices */
};

struct fj_forlist {
    int nitems;
    int16_t items[FJ_MAX_FOR_LIST]; /* sval indices */
};

struct fj_func;

struct fj_callsite {
    char *name;
    size_t nlen;
    unsigned hv;
    int nargs;
    int nlocals_live;
    int16_t arg_svals[FJ_MAX_CALL_ARGS];
    /* Cached callee resolution (validated by psh_cmdtab_gen & psh_eprog_gen) */
    unsigned long resolved_cmd_gen;
    unsigned long resolved_eprog_gen;
    Shfunc shf;
    struct fj_func *callee_fn;
    unsigned long callee_slot_gen;
    uint64_t esc_mask[2]; /* exact bitmask of caller locals that callee may access */
    int8_t sound_direct;  /* 1=direct JIT (no scope), 2=doshfunc (no scope), -1=need_scope */
};

struct fj_coldsite {
    Wordcode start_pc;
    Wordcode stop_pc; /* NULL for tail-to-end */
    uint8_t is_tail;      /* wordcode is self-ended with Z_END (no tmp_prog slice) */
    uint8_t is_func_tail; /* cold block runs to function end (no post-cold JIT code) */
    uint8_t loop_depth;
    uint8_t nlocals_live;
};

enum fj_vtype {
    VT_INT = 0,
    VT_FLT = 1,
    VT_NUM = 2
};

/* =========================================================================
 * Super-IR Opcodes
 * ========================================================================= */

enum fj_op {
    FOP_NOP = 0,
    FOP_LABEL,
    FOP_JMP,
    FOP_BACKEDGE,
    FOP_JZ,
    FOP_JNZ,
    FOP_JSTATUS_Z,
    FOP_JSTATUS_NZ,
    FOP_SET_STATUS,
    FOP_SET_STATUS_POP,
    FOP_NOT_STATUS,
    FOP_RETURN,
    FOP_RETURN_IMM,
    FOP_SHIFT,
    FOP_SET_NOMB,
    FOP_LOCAL_LIVE,

    /* Numeric value stack */
    FOP_PUSH_I,
    FOP_PUSH_F,
    FOP_POP,
    FOP_DUP,
    FOP_LOAD_LINT,
    FOP_STORE_LINT,
    FOP_INC_LINT,
    FOP_LOAD_LFLT,
    FOP_STORE_LFLT,
    FOP_LOAD_GNUM,
    FOP_STORE_GNUM,
    FOP_LOAD_GAV,
    FOP_STORE_GAV,
    FOP_LOAD_LSTR_NUM,
    FOP_LOAD_LARR_NUM,
    FOP_LOAD_ARG_NUM,
    FOP_LOAD_ARGC,
    FOP_LOAD_SLEN,
    FOP_LOAD_MLEN,
    FOP_LOAD_LARR_LEN,
    FOP_LOAD_GARR_LEN,
    FOP_STORE_TINT,
    FOP_STORE_TFLT,
    FOP_STORE_TNUM,

    /* Arithmetic & comparisons */
    FOP_ADD,
    FOP_SUB,
    FOP_MUL,
    FOP_DIV,
    FOP_MOD,
    FOP_POW,
    FOP_BAND,
    FOP_BOR,
    FOP_BXOR,
    FOP_SHL,
    FOP_SHR,
    FOP_NEG,
    FOP_BNOT,
    FOP_LNOT,
    FOP_TOBOOL,
    FOP_CMP_LT,
    FOP_CMP_LE,
    FOP_CMP_GT,
    FOP_CMP_GE,
    FOP_CMP_EQ,
    FOP_CMP_NE,
    FOP_MFUNC,

    /* Strings, arrays, assoc, conditions, case, loops, calls, cold */
    FOP_ASSIGN_LSTR,
    FOP_ASSIGN_GSTR,
    FOP_ASSIGN_LINT_SVAL,
    FOP_ASSIGN_LFLT_SVAL,
    FOP_ASSIGN_LARR_CLEAR,
    FOP_ASSIGN_LARR_PUSH,
    FOP_ASSIGN_LARR_ELEM,
    FOP_ASSIGN_LARR_CHARSPLIT,
    FOP_ASSIGN_LARR_LINESPLIT,
    FOP_ASSIGN_LARR_PPARAMS,
    FOP_ASSIGN_GARR_CLEAR,
    FOP_ASSIGN_GARR_PUSH,
    FOP_ASSIGN_GARR_ELEM,
    FOP_ASSIGN_GARR_CHARSPLIT,
    FOP_ASSOC_CLEAR,
    FOP_ASSOC_SET_I2,
    FOP_ASSOC_SET_S,
    FOP_ASSOC_HAS_I2,
    FOP_COND_NONEMPTY,
    FOP_COND_STREQ,
    FOP_COND_BMAP,
    FOP_COND_PREFIX_DYN,
    FOP_COND_PAT_VAR,
    FOP_COND_OPT_MB,
    FOP_CASE_EVAL,
    FOP_CASE_MATCH_LIT,
    FOP_CASE_MATCH_BMAP,
    FOP_PRINTF_ORD,
    FOP_PRINTF_PCTHEX,
    FOP_FOR_ITER_INIT,
    FOP_FOR_ITER_NEXT,
    FOP_CALL_DIRECT,
    FOP_EXEC_COLD
};

struct fj_ins {
    uint8_t op;
    uint8_t flags;
    int16_t a;
    int32_t b;
    int64_t imm;
};

/* =========================================================================
 * Compiled Function Descriptor & Runtime Execution Frame
 * ========================================================================= */

struct fj_frame;
typedef void (*fj_entry_fn)(struct fj_frame *fr);

enum {
    FJ_ST_EMPTY     = 0,
    FJ_ST_WARMING   = 1,
    FJ_ST_COMPILED  = 2,
    FJ_ST_REJECTED  = 3,
    FJ_ST_COMPILING = 4
};

struct fj_func {
    Wordcode prog_key;
    Eprog eprog;
    Shfunc shf;
    char *fname;
    unsigned long eprog_gen;
    unsigned long slot_gen;
    unsigned long last_used;
    unsigned call_count;
    int active_count;
    int status;
    fj_entry_fn code;

    /* Function-level local options */
    uint8_t opt_emulate_zsh;
    uint8_t opt_nomultibyte;
    uint8_t opt_extendedglob;
    uint8_t opt_noerrexit;
    uint8_t opt_lc_all_c;
    uint8_t reads_unknown_globals;
    uint8_t cold_writes_unknown;
    uint8_t has_cold;
    uint8_t has_calls;

    /* Slot counts */
    int nints;
    int nflts;
    int nstrs;
    int narrs;
    int ngpms;
    int ngavs;
    int ntints;
    int ntflts;
    int ntnums;
    int niters;

    /* Metadata */
    int nlocals;
    struct fj_local_meta *locals;
    struct fj_gpm_meta *gpm_meta;
    Param gpms[FJ_MAX_GPMS];
    unsigned long gpm_struct_gen;
    int gpm_locallevel;
    int gav_gpm_idx[FJ_MAX_GAVS];

    /* Escape analysis: all global names referenced (incl. cold blocks) */
    int nref_globals;
    char **ref_globals;

    /* Constant pools */
    int nlits;
    char **lit_strs;
    size_t *lit_lens;
    unsigned char *lit_asc;

    int nsvals;
    struct fj_sval *svals;

    int nbmaps;
    struct fj_bmap *bmaps;

    int ntmpls;
    struct fj_tmpl *tmpls;

    int nforlists;
    struct fj_forlist *forlists;

    int ncallsites;
    struct fj_callsite *callsites;

    int ncoldsites;
    struct fj_coldsite *coldsites;

    int nmfuncs;
    MathFunc *mfuncs;
    char **mfunc_names;
};

struct fj_frame {
    /* Hot header at fixed low offsets for x86-64 */
    zlong *ints;                     /* offset 0  -> R13 */
    double *flts;                    /* offset 8  -> R14 */
    Param *gpms;                     /* offset 16 -> R15 */
    struct fj_str *strs;             /* offset 24 -> RBX */
    struct fj_arr *arrs;             /* offset 32 */
    struct psh_num_arr_view *gavs;   /* offset 40 */
    zlong *tints;                    /* offset 48 */
    double *tflts;                   /* offset 56 */
    mnumber *tnums;                  /* offset 64 */
    int lastval;                     /* offset 72 */
    int ret_flag;                    /* offset 76 */
    int ret_val;                     /* offset 80 */
    int err_flag;                    /* offset 84 */
    int argc;                        /* offset 88 */
    int arg_off;                     /* offset 92 */
    int nomultibyte;                 /* offset 96 */
    int break_cnt;                   /* offset 100 */
    int cont_flag;                   /* offset 104 */
    int pad0;                        /* offset 108 */
    struct fj_func *fn;              /* offset 112 */

    /* Arguments */
    const char **argv_ptr;
    size_t *argv_len;
    unsigned char *argv_asc;

    /* 1-entry UTF-8 glyph width cache */
    unsigned char mb_cache_bytes[8];
    unsigned char mb_cache_len;
    int mb_cache_width;

    /* 1-entry sequential character/byte indexing cursor (O(1) text[i] loops!) */
    const char *idx_ptr;
    size_t idx_len;
    zlong idx_cpos;
    size_t idx_boff;
    int idx_nomb;

    /* Case subject & temp scratch */
    struct fj_str case_str;
    struct fj_str tmp_str;
    struct fj_str tmp_str2;

    /* Live bitmask for conditional branch-scoped locals */
    uint64_t cond_live[2];

    /* Active frame stack link & trap-safepoint owned arg snapshot (lazy) */
    struct fj_frame *prev_frame;
    char **argv_owned;
    int argv_owned_count;

    /* Inline storage (only [0..count-1] initialized on entry!) */
    zlong ints_buf[FJ_MAX_INTS];
    double flts_buf[FJ_MAX_FLTS];
    zlong tints_buf[FJ_MAX_TINTS];
    double tflts_buf[8];
    mnumber tnums_buf[8];
    struct fj_str strs_buf[FJ_MAX_STRS];
    struct fj_arr arrs_buf[FJ_MAX_ARRS];
    struct psh_num_arr_view gavs_buf[FJ_MAX_GAVS];
    struct fj_for_iter iters_buf[FJ_MAX_ITERS];
};

static struct fj_func fj_cache[FJ_CACHE_SIZE];
static unsigned long fj_lru_clock = 1;
static unsigned long fj_slot_gen_seq = 1;
static int fj_depth = 0;
static struct fj_frame *fj_active_frame = NULL;
static int fj_debug_mode = -1;

static int
fj_debug(void)
{
    if (fj_debug_mode < 0) {
	const char *e = getenv("PSH_FJIT_DEBUG");
	fj_debug_mode = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return fj_debug_mode;
}

static inline unsigned
fj_hash_str(const char *s, size_t len)
{
    unsigned hv = 0;
    size_t i;
    for (i = 0; i < len; i++)
	hv += (hv << 5) + (unsigned char)s[i];
    return hv;
}

static inline unsigned char
fj_check_plain_ascii(const char *s, size_t len)
{
    const unsigned char *p = (const unsigned char *)s;
    while (len >= 8) {
	uint64_t w;
	memcpy(&w, p, 8);
	if ((w & 0x8080808080808080ULL) ||
	    (((w - 0x0101010101010101ULL) & ~w & 0x8080808080808080ULL) != 0))
	    return 0;
	p += 8;
	len -= 8;
    }
    while (len--) {
	unsigned char c = *p++;
	if (c == 0 || c >= 0x80)
	    return 0;
    }
    return 1;
}

static inline int
fj_ascii8_at(const char *p)
{
    uint64_t w;
    memcpy(&w, p, 8);
    return ((w & 0x8080808080808080ULL) == 0 &&
	    (((w - 0x0101010101010101ULL) & ~w & 0x8080808080808080ULL) == 0));
}

/* =========================================================================
 * Runtime String Helpers (SSO, Metafied Zsh Strings, COW Borrowed Views)
 * ========================================================================= */

static inline void
fj_str_init(struct fj_str *s)
{
    s->ptr = s->inline_buf;
    s->len = 0;
    s->cap = FJ_SSO_CAP - 1;
    s->clen_cache = 0;
    s->clen_nomb = -1;
    s->ascii = 1;
    s->borrowed = 0;
    s->inline_buf[0] = '\0';
}

static inline void
fj_str_free(struct fj_str *s)
{
    if (!s->borrowed && s->ptr && s->ptr != s->inline_buf)
	free(s->ptr);
    s->ptr = s->inline_buf;
    s->len = 0;
    s->cap = FJ_SSO_CAP - 1;
    s->clen_cache = 0;
    s->clen_nomb = -1;
    s->ascii = 1;
    s->borrowed = 0;
    s->inline_buf[0] = '\0';
}

static void
fj_str_grow(struct fj_str *s, size_t need)
{
    size_t ncap = s->cap ? s->cap : (FJ_SSO_CAP - 1);
    char *np;
    while (ncap < need)
	ncap = (ncap < 65536) ? (ncap * 2 + 1) : (ncap + (ncap >> 1) + 1);
    if (s->borrowed) {
	np = (char *)malloc(ncap + 1);
	if (!np) return;
	if (s->len) memcpy(np, s->ptr, s->len);
	np[s->len] = '\0';
	s->borrowed = 0;
    } else if (s->ptr == s->inline_buf) {
	np = (char *)malloc(ncap + 1);
	if (!np) return;
	if (s->len) memcpy(np, s->inline_buf, s->len);
	np[s->len] = '\0';
    } else {
	np = (char *)realloc(s->ptr, ncap + 1);
	if (!np) return;
    }
    s->ptr = np;
    s->cap = ncap;
}

static inline void
fj_str_set_borrowed(struct fj_str *s, const char *p, size_t len, unsigned char asc)
{
    if (!s->borrowed && s->ptr && s->ptr != s->inline_buf)
	free(s->ptr);
    s->ptr = (char *)p;
    s->len = len;
    s->cap = 0; /* Forces fj_str_grow/COW on any direct write */
    s->clen_cache = 0;
    s->clen_nomb = -1;
    s->ascii = len ? asc : 1;
    s->borrowed = 1;
}

static void
fj_str_own(struct fj_str *s)
{
    const char *old_p;
    size_t old_len;
    unsigned char old_asc;
    if (!s->borrowed)
	return;
    old_p = s->ptr;
    old_len = s->len;
    old_asc = s->ascii;
    s->borrowed = 0;
    s->ptr = s->inline_buf;
    s->len = 0;
    s->cap = FJ_SSO_CAP - 1;
    if (old_len > s->cap) {
	char *np = (char *)malloc(old_len + 1);
	if (!np) return;
	s->ptr = np;
	s->cap = old_len;
    }
    if (old_len) memcpy(s->ptr, old_p, old_len);
    s->ptr[old_len] = '\0';
    s->len = old_len;
    s->ascii = old_len ? old_asc : 1;
}

static inline void
fj_str_set_raw(struct fj_str *s, const char *p, size_t len, unsigned char asc)
{
    if (s->borrowed) {
	s->borrowed = 0;
	s->ptr = s->inline_buf;
	s->len = 0;
	s->cap = FJ_SSO_CAP - 1;
	if (len > s->cap) {
	    if (len >= 4096) {
		char *np = (char *)malloc(len + 1);
		if (!np) return;
		s->ptr = np;
		s->cap = len;
	    } else {
		fj_str_grow(s, len);
	    }
	}
	if (len) memcpy(s->ptr, p, len);
	s->ptr[len] = '\0';
	s->len = len;
	s->clen_nomb = -1;
	s->ascii = len ? asc : 1;
	return;
    }
    {
	int self = (len && p >= s->ptr && p < s->ptr + s->len);
	size_t off = self ? (size_t)(p - s->ptr) : 0;
	if (len > s->cap) {
	    if (!self && s->ptr == s->inline_buf && len >= 4096) {
		char *np = (char *)malloc(len + 1);
		if (!np) return;
		s->ptr = np;
		s->cap = len;
	    } else {
		fj_str_grow(s, len);
	    }
	}
	if (len) {
	    const char *src = self ? (s->ptr + off) : p;
	    if (s->ptr != src)
		memmove(s->ptr, src, len);
	}
	s->ptr[len] = '\0';
	s->len = len;
	s->clen_nomb = -1;
	s->ascii = len ? asc : 1;
    }
}

static inline void
fj_str_append_raw(struct fj_str *s, const char *p, size_t len, unsigned char asc)
{
    int self;
    size_t off = 0;
    if (!len) return;
    if (s->borrowed) {
	const char *old_p = s->ptr;
	size_t old_len = s->len;
	unsigned char old_asc = s->ascii;
	size_t total = old_len + len;
	s->borrowed = 0;
	s->ptr = s->inline_buf;
	s->len = 0;
	s->cap = FJ_SSO_CAP - 1;
	if (total > s->cap)
	    fj_str_grow(s, total);
	if (old_len) memcpy(s->ptr, old_p, old_len);
	memcpy(s->ptr + old_len, p, len);
	s->len = total;
	s->ptr[total] = '\0';
	s->clen_nomb = -1;
	s->ascii = (old_asc && asc) ? 1 : 0;
	return;
    }
    self = (p >= s->ptr && p < s->ptr + s->len);
    if (self) off = (size_t)(p - s->ptr);
    if (s->len + len > s->cap)
	fj_str_grow(s, s->len + len);
    if (self) {
	/* Self-append safety (after potential reallocation) */
	memmove(s->ptr + s->len, s->ptr + off, len);
    } else {
	memcpy(s->ptr + s->len, p, len);
    }
    s->len += len;
    s->ptr[s->len] = '\0';
    s->clen_nomb = -1;
    if (!asc) s->ascii = 0;
}

static size_t
fj_fmt_zlong(char *buf, zlong v)
{
    char tmp[32];
    char *p = tmp + sizeof(tmp);
    uint64_t uv = (v < 0) ? (0ULL - (uint64_t)v) : (uint64_t)v;
    size_t n;
    do {
	*--p = (char)('0' + (uv % 10));
	uv /= 10;
    } while (uv);
    if (v < 0)
	*--p = '-';
    n = (size_t)((tmp + sizeof(tmp)) - p);
    memcpy(buf, p, n);
    buf[n] = '\0';
    return n;
}

static void
fj_str_append_zlong(struct fj_str *s, zlong v)
{
    char buf[32];
    size_t n = fj_fmt_zlong(buf, v);
    fj_str_append_raw(s, buf, n, 1);
}

static void
fj_str_append_double(struct fj_str *s, double d, int prec, int flags)
{
    char *fs;
    pushheap();
    fs = convfloat(d, prec, flags, NULL);
    if (fs) {
	size_t n = strlen(fs);
	fj_str_append_raw(s, fs, n, 1);
    }
    popheap();
}

static void
fj_str_append_mnum(struct fj_str *s, mnumber mn)
{
    if (mn.type & MN_FLOAT)
	fj_str_append_double(s, mn.u.d, 0, PM_EFLOAT);
    else
	fj_str_append_zlong(s, mn.u.l);
}

/* =========================================================================
 * Runtime Array Helpers (Vector + Zero-Copy ASCII / Compact UTF-8 Char View)
 * ========================================================================= */

static inline void
fj_arr_init(struct fj_arr *a)
{
    a->kind = FJ_ARR_VEC;
    a->len = 0;
    a->cap = 0;
    a->elems = NULL;
    a->src_copy = NULL;
    a->src_len = 0;
    a->offs = NULL;
}

static void
fj_arr_clear(struct fj_arr *a)
{
    size_t i;
    if (a->kind == FJ_ARR_VEC) {
	for (i = 0; i < a->len; i++)
	    fj_str_free(&a->elems[i]);
	a->len = 0;
    } else {
	free(a->src_copy);
	free(a->offs);
	a->src_copy = NULL;
	a->src_len = 0;
	a->offs = NULL;
	a->kind = FJ_ARR_VEC;
	a->len = 0;
    }
}

static void
fj_arr_free(struct fj_arr *a)
{
    fj_arr_clear(a);
    free(a->elems);
    a->elems = NULL;
    a->cap = 0;
}

static void
fj_arr_ensure_cap(struct fj_arr *a, size_t need)
{
    struct fj_str *old_elems;
    size_t ncap, i;
    if (need <= a->cap) return;
    ncap = a->cap ? a->cap : 8;
    while (ncap < need)
	ncap = (ncap < 65536) ? (ncap * 2) : (ncap + (ncap >> 1));
    old_elems = a->elems;
    a->elems = (struct fj_str *)realloc(old_elems, ncap * sizeof(struct fj_str));
    if (old_elems && a->elems && a->elems != old_elems) {
	/* Re-anchor SSO inline_buf pointers after realloc relocation */
	for (i = 0; i < a->len; i++) {
	    if (a->elems[i].cap == FJ_SSO_CAP - 1)
		a->elems[i].ptr = a->elems[i].inline_buf;
	}
    }
    a->cap = ncap;
}

static void
fj_arr_get_view(const struct fj_arr *a, zlong idx1,
		const char **ptr_out, size_t *len_out, unsigned char *asc_out)
{
    zlong pos = (idx1 < 0) ? ((zlong)a->len + idx1) : (idx1 - 1);
    if (pos < 0 || (size_t)pos >= a->len) {
	*ptr_out = "";
	*len_out = 0;
	if (asc_out) *asc_out = 1;
	return;
    }
    if (a->kind == FJ_ARR_VEC) {
	const struct fj_str *e = &a->elems[pos];
	*ptr_out = e->ptr;
	*len_out = e->len;
	if (asc_out) *asc_out = e->ascii;
    } else if (a->kind == FJ_ARR_CHAR_ASC) {
	*ptr_out = a->src_copy + pos;
	*len_out = 1;
	if (asc_out) *asc_out = 1;
    } else {
	uint32_t s = a->offs[pos];
	uint32_t e = a->offs[pos + 1];
	*ptr_out = a->src_copy + s;
	*len_out = (size_t)(e - s);
	if (asc_out) *asc_out = (e - s == 1 && (unsigned char)a->src_copy[s] < 0x80) ? 1 : 0;
    }
}

static void
fj_arr_materialize(struct fj_arr *a)
{
    size_t i, n;
    char *src;
    uint32_t *offs;
    int old_kind = a->kind;
    if (old_kind == FJ_ARR_VEC)
	return;
    n = a->len;
    src = a->src_copy;
    offs = a->offs;
    a->kind = FJ_ARR_VEC;
    a->src_copy = NULL;
    a->src_len = 0;
    a->offs = NULL;
    a->len = 0;
    if (n > 0) {
	fj_arr_ensure_cap(a, n);
	for (i = 0; i < n; i++) {
	    fj_str_init(&a->elems[i]);
	    if (old_kind == FJ_ARR_CHAR_ASC) {
		fj_str_set_raw(&a->elems[i], src + i, 1, 1);
	    } else {
		uint32_t s = offs[i], e = offs[i + 1];
		fj_str_set_raw(&a->elems[i], src + s, (size_t)(e - s),
			       (e - s == 1 && (unsigned char)src[s] < 0x80) ? 1 : 0);
	    }
	}
	a->len = n;
    }
    free(src);
    free(offs);
}

static void
fj_arr_push_raw(struct fj_arr *a, const char *p, size_t len, unsigned char asc)
{
    if (a->kind != FJ_ARR_VEC)
	fj_arr_materialize(a);
    if (a->len >= a->cap)
	fj_arr_ensure_cap(a, a->len + 1);
    fj_str_init(&a->elems[a->len]);
    fj_str_set_raw(&a->elems[a->len], p, len, asc);
    a->len++;
}

static struct fj_str *
fj_arr_elem_slot(struct fj_arr *a, zlong idx1)
{
    size_t pos, i;
    if (a->kind != FJ_ARR_VEC)
	fj_arr_materialize(a);
    if (idx1 <= 0) {
	zlong p = (zlong)a->len + idx1;
	if (p < 0) return NULL;
	pos = (size_t)p;
    } else {
	pos = (size_t)(idx1 - 1);
    }
    if (pos >= a->len) {
	if (pos > a->len + 16384)
	    return NULL;
	fj_arr_ensure_cap(a, pos + 1);
	for (i = a->len; i <= pos; i++)
	    fj_str_init(&a->elems[i]);
	a->len = pos + 1;
    }
    return &a->elems[pos];
}

static void
fj_arr_set_charsplit_raw(struct fj_arr *a, const char *p, size_t len,
			 unsigned char asc, int nomb)
{
    fj_arr_clear(a);
    if (!len)
	return;
    a->src_copy = (char *)malloc(len + 1);
    memcpy(a->src_copy, p, len);
    a->src_copy[len] = '\0';
    a->src_len = len;

    if (asc) {
	a->kind = FJ_ARR_CHAR_ASC;
	a->len = len;
	a->offs = NULL;
	return;
    }
    /* Build compact byte-offset table (1 byte per char in nomb, UTF-8 in mb) */
    {
	uint32_t *offs = (uint32_t *)malloc((len + 1) * sizeof(uint32_t));
	size_t n = 0;
	const char *cur = a->src_copy;
	const char *end = a->src_copy + len;
	if (nomb) {
	    while (cur < end) {
		offs[n++] = (uint32_t)(cur - a->src_copy);
		cur += (*cur == Meta && cur + 1 < end) ? 2 : 1;
	    }
	} else {
	    MB_METACHARINIT();
	    while (cur < end) {
		offs[n++] = (uint32_t)(cur - a->src_copy);
		if ((unsigned char)*cur < 0x80 && *cur != Meta) {
		    cur++;
		} else {
		    int clen = MB_METACHARLEN((char *)cur);
		    if (clen <= 0) clen = 1;
		    cur += clen;
		    if (cur > end) cur = end;
		}
	    }
	}
	offs[n] = (uint32_t)len;
	a->kind = FJ_ARR_CHAR_MB;
	a->len = n;
	a->offs = offs;
    }
}

static void
fj_arr_set_linesplit_raw(struct fj_arr *a, const char *p, size_t len,
			 unsigned char asc)
{
    const char *cur = p, *end = p + len;
    fj_arr_clear(a);
    /* Zsh "${(@ps:\n:)text}" preserves empty fields; empty string -> 1 empty elem */
    for (;;) {
	const char *nl = (const char *)memchr(cur, '\n', (size_t)(end - cur));
	if (!nl) {
	    fj_arr_push_raw(a, cur, (size_t)(end - cur), asc);
	    break;
	}
	fj_arr_push_raw(a, cur, (size_t)(nl - cur), asc);
	cur = nl + 1;
    }
}

static void
fj_arr_join_into(const struct fj_arr *a, int has_range, zlong lo1, zlong hi1,
		 struct fj_str *dst, int append)
{
    zlong lo, hi;
    size_t i, total = 0;

    if (!append)
	fj_str_set_raw(dst, "", 0, 1);
    if (!a->len)
	return;
    if (!has_range) {
	lo = 0;
	hi = (zlong)a->len - 1;
    } else {
	lo = (lo1 < 0) ? ((zlong)a->len + lo1) : (lo1 > 0 ? lo1 - 1 : 0);
	hi = (hi1 < 0) ? ((zlong)a->len + hi1) : (hi1 > 0 ? hi1 - 1 : -1);
	if (lo < 0) lo = 0;
	if (hi >= (zlong)a->len) hi = (zlong)a->len - 1;
	if (lo > hi)
	    return;
    }

    if (a->kind == FJ_ARR_CHAR_ASC) {
	fj_str_append_raw(dst, a->src_copy + lo, (size_t)(hi - lo + 1), 1);
	return;
    }
    if (a->kind == FJ_ARR_CHAR_MB) {
	uint32_t s = a->offs[lo];
	uint32_t e = a->offs[hi + 1];
	fj_str_append_raw(dst, a->src_copy + s, (size_t)(e - s), 0);
	return;
    }
    for (i = (size_t)lo; i <= (size_t)hi; i++)
	total += a->elems[i].len;
    if (dst->len + total > dst->cap)
	fj_str_grow(dst, dst->len + total);
    for (i = (size_t)lo; i <= (size_t)hi; i++) {
	if (a->elems[i].len) {
	    memcpy(dst->ptr + dst->len, a->elems[i].ptr, a->elems[i].len);
	    dst->len += a->elems[i].len;
	    if (!a->elems[i].ascii) dst->ascii = 0;
	}
    }
    dst->ptr[dst->len] = '\0';
}

/* =========================================================================
 * Runtime UTF-8 / Display Width / Indexing / Slicing / Trim / Replace
 * ========================================================================= */

static zlong
fj_display_width(struct fj_frame *fr, const char *p, size_t len, unsigned char asc)
{
    if (!len) return 0;
    if (len == 1 && (unsigned char)p[0] >= 0x20 && (unsigned char)p[0] <= 0x7e)
	return 1;
    if (fr->nomultibyte) {
	/* Byte count (unmetafied) */
	if (asc) return (zlong)len;
	size_t i, n = 0;
	for (i = 0; i < len; i++) {
	    if (p[i] == Meta && i + 1 < len) i++;
	    n++;
	}
	return (zlong)n;
    }
    if (asc) {
	/* Check all printable 0x20..0x7E fast */
	size_t i;
	int all_print = 1;
	for (i = 0; i < len; i++) {
	    unsigned char c = (unsigned char)p[i];
	    if (c < 0x20 || c > 0x7e) { all_print = 0; break; }
	}
	if (all_print)
	    return (zlong)len;
    }
    /* 1-entry UTF-8 glyph display width cache (huge win for repeated CJK/emoji) */
    if (len <= 8 && fr->mb_cache_len == (unsigned char)len &&
	memcmp(fr->mb_cache_bytes, p, len) == 0)
	return (zlong)fr->mb_cache_width;
    {
	int w;
	if (p[len] == '\0') {
	    w = (int)MB_METASTRLEN2((char *)p, 1);
	} else {
	    char tmp[32];
	    if (len < sizeof(tmp)) {
		memcpy(tmp, p, len);
		tmp[len] = '\0';
		w = (int)MB_METASTRLEN2(tmp, 1);
	    } else {
		char *hb = (char *)malloc(len + 1);
		memcpy(hb, p, len);
		hb[len] = '\0';
		w = (int)MB_METASTRLEN2(hb, 1);
		free(hb);
	    }
	}
	if (len <= 8) {
	    memcpy(fr->mb_cache_bytes, p, len);
	    fr->mb_cache_len = (unsigned char)len;
	    fr->mb_cache_width = w;
	}
	return (zlong)w;
    }
}

static zlong
fj_char_len(struct fj_frame *fr, const char *p, size_t len, unsigned char asc)
{
    if (!len) return 0;
    if (asc) return (zlong)len;
    if (fr->nomultibyte) {
	size_t i = 0, n = 0;
	while (i + 8 <= len) {
	    if (fj_ascii8_at(p + i)) {
		i += 8;
		n += 8;
		continue;
	    }
	    if (p[i] == Meta && i + 1 < len) i++;
	    i++;
	    n++;
	}
	for (; i < len; i++) {
	    if (p[i] == Meta && i + 1 < len) i++;
	    n++;
	}
	return (zlong)n;
    }
    if (fj_check_plain_ascii(p, len))
	return (zlong)len;
    if (p[len] == '\0')
	return (zlong)MB_METASTRLEN((char *)p);
    {
	char *hb = (char *)malloc(len + 1);
	zlong r;
	memcpy(hb, p, len);
	hb[len] = '\0';
	r = (zlong)MB_METASTRLEN(hb);
	free(hb);
	return r;
    }
}

/* Walk backward k > 0 chars from endp toward base s.
 * In nomultibyte mode: exact for all bytes including Meta pairs.
 * In multibyte mode: exact for pure-ASCII tails; returns 0 on non-ASCII/Meta
 * so the caller falls back to forward MB_METACHARLEN.
 * Returns: 1 = stepped k cleanly; -1 = fewer than k chars (*pos_out = s); 0 = fallback. */
static inline int
fj_step_back_chars(const char *s, const char *endp, zlong k,
		   int nomb, const char **pos_out)
{
    const char *cur = endp;
    if (nomb) {
	while (k > 0 && cur > s) {
	    if (k >= 8 && cur - s >= 9 && cur[-9] != Meta &&
		fj_ascii8_at(cur - 8)) {
		cur -= 8;
		k -= 8;
	    } else if (cur - s >= 2 && cur[-2] == Meta) {
		cur -= 2;
		k--;
	    } else {
		cur--;
		k--;
	    }
	}
	*pos_out = cur;
	return k == 0 ? 1 : -1;
    }
    while (k > 0 && cur > s) {
	if (k >= 8 && cur - s >= 9 && cur[-9] != Meta &&
	    fj_ascii8_at(cur - 8)) {
	    cur -= 8;
	    k -= 8;
	} else if ((unsigned char)cur[-1] <= 0x7f && (unsigned char)cur[-1] > 0 &&
		   (cur - s < 2 || cur[-2] != Meta)) {
	    cur--;
	    k--;
	} else {
	    return 0;
	}
    }
    *pos_out = cur;
    return k == 0 ? 1 : -1;
}

static void
fj_str_slice_raw(struct fj_frame *fr, const char *p, size_t len, unsigned char asc,
		 zlong lo1, zlong hi1, int is_single, struct fj_str *dst, int append)
{
    if (!append)
	fj_str_set_raw(dst, "", 0, 1);
    if (!len) return;
    if (is_single) hi1 = lo1;

    if (asc) {
	zlong n = (zlong)len;
	zlong lo = (lo1 < 0) ? (n + lo1) : (lo1 > 0 ? lo1 - 1 : 0);
	zlong hi = (hi1 < 0) ? (n + hi1) : (hi1 > 0 ? hi1 - 1 : -1);
	if (is_single && lo1 == 0) return;
	if (lo < 0) lo = 0;
	if (hi >= n) hi = n - 1;
	if (lo <= hi)
	    fj_str_append_raw(dst, p + lo, (size_t)(hi - lo + 1), 1);
	return;
    }

    /* Non-ASCII or Meta string: fast O(1) sequential cursor for positive single-char indexing! */
    if (is_single && lo1 == 0) return;
    if (is_single && lo1 > 0) {
	zlong target = lo1 - 1;
	const char *cur = p, *end = p + len;
	zlong idx = 0;
	if (fr->idx_ptr == p && fr->idx_len == len &&
	    fr->idx_nomb == fr->nomultibyte &&
	    fr->idx_cpos <= target && fr->idx_boff <= len) {
	    idx = fr->idx_cpos;
	    cur = p + fr->idx_boff;
	}
	if (fr->nomultibyte) {
	    while (cur < end && idx < target) {
		if (target - idx >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8;
		    idx += 8;
		    continue;
		}
		cur += (*cur == Meta && cur + 1 < end) ? 2 : 1;
		idx++;
	    }
	    if (cur < end) {
		size_t step = (*cur == Meta && cur + 1 < end) ? 2 : 1;
		fr->idx_ptr = p;
		fr->idx_len = len;
		fr->idx_nomb = 1;
		fr->idx_cpos = target + 1;
		fr->idx_boff = (size_t)((cur + step) - p);
		fj_str_append_raw(dst, cur, step, (step == 1 && (unsigned char)*cur < 0x80) ? 1 : 0);
	    }
	    return;
	} else {
	    MB_METACHARINIT();
	    while (cur < end && idx < target) {
		int step;
		if (target - idx >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8;
		    idx += 8;
		    continue;
		}
		step = ((unsigned char)*cur < 0x80 && *cur != Meta)
		    ? 1 : MB_METACHARLEN((char *)cur);
		if (step <= 0) step = 1;
		cur += step;
		if (cur > end) cur = end;
		idx++;
	    }
	    if (cur < end) {
		int step = ((unsigned char)*cur < 0x80 && *cur != Meta)
		    ? 1 : MB_METACHARLEN((char *)cur);
		if (step <= 0) step = 1;
		if (cur + step > end) step = (int)(end - cur);
		fr->idx_ptr = p;
		fr->idx_len = len;
		fr->idx_nomb = 0;
		fr->idx_cpos = target + 1;
		fr->idx_boff = (size_t)((cur + step) - p);
		fj_str_append_raw(dst, cur, (size_t)step,
				  (step == 1 && (unsigned char)*cur < 0x80) ? 1 : 0);
	    }
	    return;
	}
    }

    /* Fast path for positive range slice [lo1, hi1] (lo1 >= 0, hi1 > 0):
     * walk only up to hi1 chars without scanning the full string length! */
    if (!is_single && lo1 >= 0 && hi1 > 0) {
	zlong lo = (lo1 > 0) ? (lo1 - 1) : 0;
	zlong hi = hi1 - 1;
	zlong idx = 0;
	const char *cur = p, *end = p + len, *sptr = NULL, *eptr = NULL;
	if (lo > hi) return;
	if (fr->nomultibyte) {
	    while (cur < end && idx < lo) {
		if (lo - idx >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		cur += (*cur == Meta && cur + 1 < end) ? 2 : 1;
		idx++;
	    }
	    if (cur >= end) return;
	    sptr = cur;
	    while (cur < end && idx <= hi) {
		zlong rem = hi - idx + 1;
		if (rem >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		cur += (*cur == Meta && cur + 1 < end) ? 2 : 1;
		idx++;
	    }
	    eptr = cur;
	} else {
	    MB_METACHARINIT();
	    while (cur < end && idx < lo) {
		int step;
		if (lo - idx >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		step = ((unsigned char)*cur < 0x80 && *cur != Meta)
		    ? 1 : MB_METACHARLEN((char *)cur);
		if (step <= 0) step = 1;
		cur += step;
		if (cur > end) cur = end;
		idx++;
	    }
	    if (cur >= end) return;
	    sptr = cur;
	    while (cur < end && idx <= hi) {
		zlong rem = hi - idx + 1;
		int step;
		if (rem >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		step = ((unsigned char)*cur < 0x80 && *cur != Meta)
		    ? 1 : MB_METACHARLEN((char *)cur);
		if (step <= 0) step = 1;
		cur += step;
		if (cur > end) cur = end;
		idx++;
	    }
	    eptr = cur;
	}
	if (sptr && eptr > sptr)
	    fj_str_append_raw(dst, sptr, (size_t)(eptr - sptr), 0);
	return;
    }

    /* Fast backward path for pure negative slice [lo1, hi1] (lo1 < 0, hi1 < 0) */
    if (lo1 < 0 && hi1 < 0 && (fr->nomultibyte || psh_ctype_is_utf8())) {
	const char *eptr = p + len, *sptr = NULL;
	zlong k_hi, k_span;
	int rc;
	if (lo1 > hi1) return;
	k_hi = -hi1 - 1;
	if (k_hi > 0) {
	    rc = fj_step_back_chars(p, p + len, k_hi, fr->nomultibyte, &eptr);
	    if (rc == 0) goto general_slice;
	    if (rc < 0 || eptr <= p) return;
	}
	k_span = hi1 - lo1 + 1;
	rc = fj_step_back_chars(p, eptr, k_span, fr->nomultibyte, &sptr);
	if (rc == 0) goto general_slice;
	/* rc == 1 (exact) or rc == -1 (clamped to p): either way sptr..eptr is exact */
	if (eptr > sptr)
	    fj_str_append_raw(dst, sptr, (size_t)(eptr - sptr),
			      fr->nomultibyte ? 0 : 1);
	return;
    }

general_slice:
    {
	zlong clen = fj_char_len(fr, p, len, 0);
	zlong lo = (lo1 < 0) ? (clen + lo1) : (lo1 > 0 ? lo1 - 1 : 0);
	zlong hi = (hi1 < 0) ? (clen + hi1) : (hi1 > 0 ? hi1 - 1 : -1);
	zlong idx = 0;
	const char *cur = p, *end = p + len, *sptr = NULL, *eptr = NULL;
	if (lo < 0) lo = 0;
	if (hi >= clen) hi = clen - 1;
	if (lo > hi) return;

	if (fr->nomultibyte) {
	    while (cur < end && idx < lo) {
		if (lo - idx >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		cur += (*cur == Meta && cur + 1 < end) ? 2 : 1;
		idx++;
	    }
	    if (cur >= end) return;
	    sptr = cur;
	    while (cur < end && idx <= hi) {
		zlong rem = hi - idx + 1;
		if (rem >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		cur += (*cur == Meta && cur + 1 < end) ? 2 : 1;
		idx++;
	    }
	    eptr = cur;
	} else {
	    MB_METACHARINIT();
	    while (cur < end && idx < lo) {
		int step;
		if (lo - idx >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		step = ((unsigned char)*cur < 0x80 && *cur != Meta)
		    ? 1 : MB_METACHARLEN((char *)cur);
		if (step <= 0) step = 1;
		cur += step;
		if (cur > end) cur = end;
		idx++;
	    }
	    if (cur >= end) return;
	    sptr = cur;
	    while (cur < end && idx <= hi) {
		zlong rem = hi - idx + 1;
		int step;
		if (rem >= 8 && (size_t)(end - cur) >= 8 && fj_ascii8_at(cur)) {
		    cur += 8; idx += 8; continue;
		}
		step = ((unsigned char)*cur < 0x80 && *cur != Meta)
		    ? 1 : MB_METACHARLEN((char *)cur);
		if (step <= 0) step = 1;
		cur += step;
		if (cur > end) cur = end;
		idx++;
	    }
	    eptr = cur;
	}
	if (sptr && eptr && eptr > sptr)
	    fj_str_append_raw(dst, sptr, (size_t)(eptr - sptr), 0);
    }
}

static void
fj_str_replace_lit_into(const char *p, size_t len, unsigned char asc,
			const char *sep, size_t slen,
			const char *rep, size_t rlen, unsigned char rasc,
			struct fj_str *dst, int append)
{
    const char *cur = p, *end = p + len;
    if (!append)
	fj_str_set_raw(dst, "", 0, 1);
    if (!len || !slen) {
	fj_str_append_raw(dst, p, len, asc);
	return;
    }
    if (slen == 1) {
	unsigned char sb = (unsigned char)sep[0];
	while (cur < end) {
	    const char *hit = (const char *)memchr(cur, sb, (size_t)(end - cur));
	    if (!hit) {
		fj_str_append_raw(dst, cur, (size_t)(end - cur), asc);
		break;
	    }
	    /* Guard against Meta-escaped byte matching sb */
	    if (hit > cur && hit[-1] == Meta) {
		fj_str_append_raw(dst, cur, (size_t)(hit - cur + 1), asc);
		cur = hit + 1;
		continue;
	    }
	    if (hit > cur)
		fj_str_append_raw(dst, cur, (size_t)(hit - cur), asc);
	    if (rlen)
		fj_str_append_raw(dst, rep, rlen, rasc);
	    cur = hit + 1;
	}
    } else {
	while (cur < end) {
	    const char *hit = NULL;
	    const char *scan = cur;
	    while ((size_t)(end - scan) >= slen) {
		const char *c0 = (const char *)memchr(scan, (unsigned char)sep[0],
						      (size_t)(end - scan - slen + 1));
		if (!c0) break;
		if (memcmp(c0, sep, slen) == 0 && !(c0 > cur && c0[-1] == Meta)) {
		    hit = c0;
		    break;
		}
		scan = c0 + 1;
	    }
	    if (!hit) {
		fj_str_append_raw(dst, cur, (size_t)(end - cur), asc);
		break;
	    }
	    if (hit > cur)
		fj_str_append_raw(dst, cur, (size_t)(hit - cur), asc);
	    if (rlen)
		fj_str_append_raw(dst, rep, rlen, rasc);
	    cur = hit + slen;
	}
    }
}

/* =========================================================================
 * Runtime 256-bit Byte Class / SWAR / Glob Pattern Matcher
 * ========================================================================= */

static inline int
fj_bmap_bit(const struct fj_bmap *bm, unsigned char b)
{
    return (int)((bm->bits[b >> 6] >> (b & 63)) & 1ULL);
}

static int
fj_bmap_match_raw(struct fj_frame *fr, const struct fj_bmap *bm,
		  const char *p, size_t len, unsigned char asc)
{
    const unsigned char *up = (const unsigned char *)p;
    size_t i;

    switch (bm->kind) {
    case BM_WILDCARD:
	return 1;

    case BM_BYTE: {
	unsigned char target = bm->match_byte;
	if (!len) return 0;
	if (asc && target < 0x80 && target > 0)
	    return memchr(p, target, len) != NULL;
	for (i = 0; i < len; i++) {
	    unsigned char b = up[i];
	    if (b == (unsigned char)Meta && i + 1 < len)
		b = (unsigned char)(up[++i] ^ 32);
	    if (b == target)
		return 1;
	}
	return 0;
    }

    case BM_SPACE_CHAR:
	if (!len) return 0;
	if (len == 1) {
	    unsigned char b = up[0];
	    return (b == ' ' || b == '\t' || b == '\n' ||
		    b == '\r' || b == '\v' || b == '\f');
	}
	if (!fr->nomultibyte && p[len] == '\0') {
	    convchar_t wc;
	    MB_METACHARINIT();
	    int clen = MB_METACHARLENCONV((char *)p, &wc);
	    return (clen == (int)len && wc != WEOF && iswspace((wint_t)wc));
	}
	return 0;

    case BM_SINGLE_CLASS: {
	unsigned char b;
	if (!len) return 0;
	if (len == 1) {
	    b = up[0];
	    if (b == (unsigned char)Meta) return 0;
	    return fj_bmap_bit(bm, b) ^ bm->negated;
	}
	if (len == 2 && up[0] == (unsigned char)Meta) {
	    b = (unsigned char)(up[1] ^ 32);
	    return fj_bmap_bit(bm, b) ^ bm->negated;
	}
	/* Multi-byte character: only matches if negated in multibyte mode */
	if (!fr->nomultibyte && p[len] == '\0') {
	    MB_METACHARINIT();
	    if (MB_METACHARLEN((char *)p) == (int)len)
		return bm->negated ? 1 : 0;
	}
	return 0;
    }

    case BM_ANY_NOT:
	if (!len) return 0;
	if (bm->is_print_ascii) {
	    /* SWAR printable ASCII 0x20..0x7E fast scan */
	    i = 0;
	    while (i + 8 <= len) {
		uint64_t w;
		memcpy(&w, up + i, 8);
		if (((w & 0x8080808080808080ULL) != 0) ||
		    (((w - 0x2020202020202020ULL) & 0x8080808080808080ULL) != 0) ||
		    (((w + 0x0101010101010101ULL) & 0x8080808080808080ULL) != 0))
		    return 1;
		i += 8;
	    }
	    for (; i < len; i++) {
		unsigned char b = up[i];
		if (b < 0x20 || b > 0x7e)
		    return 1;
	    }
	    return 0;
	}
	if (asc) {
	    for (i = 0; i < len; i++) {
		if (!fj_bmap_bit(bm, up[i]))
		    return 1;
	    }
	    return 0;
	}
	for (i = 0; i < len; i++) {
	    unsigned char b = up[i];
	    if (b == (unsigned char)Meta && i + 1 < len)
		b = (unsigned char)(up[++i] ^ 32);
	    if (!fj_bmap_bit(bm, b))
		return 1;
	}
	return 0;

    case BM_ANY_IN:
	if (!len) return 0;
	/* Special fast path: *[$'\x80'-$'\xff']* on known plain ASCII -> 0! */
	if (asc && bm->bits[0] == 0 && bm->bits[1] == 0)
	    return 0;
	if (asc) {
	    for (i = 0; i < len; i++) {
		if (fj_bmap_bit(bm, up[i]))
		    return 1;
	    }
	    return 0;
	}
	for (i = 0; i < len; i++) {
	    unsigned char b = up[i];
	    if (b == (unsigned char)Meta && i + 1 < len)
		b = (unsigned char)(up[++i] ^ 32);
	    if (fj_bmap_bit(bm, b))
		return 1;
	}
	return 0;

    case BM_PREFIX: {
	const char *lp = fr->fn->lit_strs[bm->lit_idx];
	size_t ll = fr->fn->lit_lens[bm->lit_idx];
	return (len >= ll && (ll == 0 || memcmp(p, lp, ll) == 0));
    }

    case BM_SUFFIX: {
	const char *lp = fr->fn->lit_strs[bm->lit_idx];
	size_t ll = fr->fn->lit_lens[bm->lit_idx];
	return (len >= ll && (ll == 0 || memcmp(p + len - ll, lp, ll) == 0));
    }

    case BM_ALT_LITS: {
	int k;
	for (k = 0; k < bm->n_alts; k++) {
	    int li = bm->alt_lits[k];
	    size_t ll = fr->fn->lit_lens[li];
	    if (len == ll && (ll == 0 || memcmp(p, fr->fn->lit_strs[li], ll) == 0))
		return 1;
	}
	return 0;
    }
    }
    return 0;
}

/* =========================================================================
 * Runtime Global Param & Shadow Numeric Array Helpers
 * ========================================================================= */

static void
fj_refresh_gpms(struct fj_frame *fr)
{
    struct fj_func *fn = fr->fn;
    int i;
    if (fn->gpm_struct_gen == psh_param_struct_gen &&
	fn->gpm_locallevel == locallevel)
	return;
    for (i = 0; i < fn->ngpms; i++) {
	fn->gpms[i] = psh_pm_resolve_std(fn->gpm_meta[i].name,
					 fn->gpm_meta[i].nlen,
					 fn->gpm_meta[i].hv);
    }
    fn->gpm_struct_gen = psh_param_struct_gen;
    fn->gpm_locallevel = locallevel;
}

static void
fj_refresh_gavs(struct fj_frame *fr)
{
    struct fj_func *fn = fr->fn;
    int i;
    for (i = 0; i < fn->ngavs; i++) {
	Param pm = fn->gpms[fn->gav_gpm_idx[i]];
	if (!pm || !psh_num_arr_acquire(pm, &fr->gavs[i]))
	    memset(&fr->gavs[i], 0, sizeof(fr->gavs[i]));
    }
}

static void
fj_flush_gavs(struct fj_frame *fr)
{
    struct fj_func *fn = fr->fn;
    int i;
    for (i = 0; i < fn->ngavs; i++) {
	if (fr->gavs[i].pm && fr->gavs[i].dirty_lo &&
	    *fr->gavs[i].dirty_lo < *fr->gavs[i].dirty_hi)
	    psh_num_arr_flush(fr->gavs[i].pm);
    }
}

static Param
fj_ensure_global_param(struct fj_frame *fr, int gpm_idx, int want_type)
{
    struct fj_func *fn = fr->fn;
    Param pm = fn->gpms[gpm_idx];
    if (pm && !(pm->node.flags & (PM_UNSET | PM_AUTOLOAD)))
	return pm;
    /* Create global parameter using standard Zsh path */
    {
	const char *name = fn->gpm_meta[gpm_idx].name;
	if (want_type == PM_SCALAR) {
	    pm = createparam((char *)name, PM_SCALAR);
	} else if (want_type == PM_ARRAY) {
	    pm = createparam((char *)name, PM_ARRAY);
	} else if (want_type == PM_HASHED) {
	    pm = createparam((char *)name, PM_HASHED);
	} else {
	    pm = createparam((char *)name, PM_SCALAR);
	}
	fn->gpm_struct_gen = 0; /* force refresh */
	fj_refresh_gpms(fr);
	return fn->gpms[gpm_idx];
    }
}

static void fj_materialize_locals(struct fj_frame *fr, int nloc, const uint64_t *mask);
static void fj_syncback_locals(struct fj_frame *fr, int nloc, const uint64_t *mask);

/* Evaluate an arbitrary dynamic math expression string with all currently-live
 * JIT locals materialized in a temporary param scope and synced back after. */
static mnumber
fj_rt_matheval_scoped(struct fj_frame *fr, const char *p, size_t len)
{
    mnumber mn;
    struct fj_func *fn = fr->fn;
    char *expr;

    pushheap();
    expr = dupstrpfx(p, len);
    if (fn->nlocals > 0 && (fr->cond_live[0] | fr->cond_live[1]) != 0) {
	if (fn->ngavs)
	    fj_flush_gavs(fr);
	queue_signals();
	startparamscope();
	fj_materialize_locals(fr, fn->nlocals, NULL);
	unqueue_signals();
	mn = matheval(expr);
	if (errflag)
	    fr->err_flag = 1;
	queue_signals();
	if (!errflag)
	    fj_syncback_locals(fr, fn->nlocals, NULL);
	endparamscope();
	psh_param_struct_gen++;
	unqueue_signals();
	fn->gpm_struct_gen = 0;
	fj_refresh_gpms(fr);
	if (fn->ngavs)
	    fj_refresh_gavs(fr);
    } else {
	mn = matheval(expr);
	if (errflag)
	    fr->err_flag = 1;
    }
    popheap();
    return mn;
}

static void
fj_rt_gpm_read_num(struct fj_frame *fr, int gpm_idx, mnumber *out)
{
    Param pm = fr->gpms[gpm_idx];
    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
	out->type = MN_INTEGER;
	out->u.l = 0;
	return;
    }
    switch (PM_TYPE(pm->node.flags)) {
    case PM_INTEGER:
	out->type = MN_INTEGER;
	out->u.l = pm->gsu.i->getfn(pm);
	return;
    case PM_FFLOAT:
    case PM_EFLOAT:
	out->type = MN_FLOAT;
	out->u.d = pm->gsu.f->getfn(pm);
	return;
    case PM_SCALAR: {
	const char *sv = pm->gsu.s->getfn(pm);
	if (!sv || !*sv) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return;
	}
	if (psh_parse_math_elem_num(sv, out))
	    return;
	*out = fj_rt_matheval_scoped(fr, sv, strlen(sv));
	return;
    }
    default:
	out->type = MN_INTEGER;
	out->u.l = 0;
	return;
    }
}

static void
fj_rt_gpm_write_num(struct fj_frame *fr, int gpm_idx, const mnumber *val)
{
    Param pm = fr->gpms[gpm_idx];
    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
	pm = fj_ensure_global_param(fr, gpm_idx, PM_SCALAR);
	if (!pm) return;
    }
    if (pm->node.flags & (PM_READONLY | PM_RESTRICTED)) {
	zerr("read-only variable: %s", pm->node.nam);
	fr->err_flag = 1;
	return;
    }
    switch (PM_TYPE(pm->node.flags)) {
    case PM_INTEGER:
	if (pm->gsu.i == &stdinteger_gsu && !pm->env)
	    pm->u.val = (val->type & MN_FLOAT) ? (zlong)val->u.d : val->u.l;
	else
	    pm->gsu.i->setfn(pm, (val->type & MN_FLOAT) ? (zlong)val->u.d : val->u.l);
	return;
    case PM_FFLOAT:
    case PM_EFLOAT:
	if (pm->gsu.f == &stdfloat_gsu && !pm->env)
	    pm->u.dval = (val->type & MN_FLOAT) ? val->u.d : (double)val->u.l;
	else
	    pm->gsu.f->setfn(pm, (val->type & MN_FLOAT) ? val->u.d : (double)val->u.l);
	return;
    case PM_SCALAR: {
	if (val->type & MN_FLOAT) {
	    char *fs;
	    pushheap();
	    fs = convfloat(val->u.d, 0, PM_EFLOAT, NULL);
	    if (!psh_pm_scalar_set(pm, fs, strlen(fs), 1))
		pm->gsu.s->setfn(pm, ztrdup(fs));
	    popheap();
	} else {
	    char buf[32];
	    size_t n = fj_fmt_zlong(buf, val->u.l);
	    if (!psh_pm_scalar_set(pm, buf, n, 1))
		pm->gsu.s->setfn(pm, ztrdup(buf));
	}
	return;
    }
    default:
	break;
    }
}

static void
fj_rt_gav_read(struct fj_frame *fr, int gav_idx, zlong idx1, mnumber *out)
{
    struct psh_num_arr_view *v = &fr->gavs[gav_idx];
    if (v->vals && idx1 >= 1 && (size_t)(idx1 - 1) < v->len) {
	size_t pos = (size_t)(idx1 - 1);
	unsigned char tag = v->tags[pos];
	if (tag == 1 || tag == 2) {
	    *out = v->vals[pos];
	    return;
	}
	if (tag == 0 && psh_num_arr_fill_elem(v, pos, out)) {
	    return;
	}
    }
    {
	Param pm = fr->gpms[fr->fn->gav_gpm_idx[gav_idx]];
	if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return;
	}
	if (PM_TYPE(pm->node.flags) == PM_HASHED) {
	    char kbuf[32];
	    size_t klen = fj_fmt_zlong(kbuf, idx1);
	    const char *vp = NULL;
	    size_t vl = 0;
	    if (psh_pm_assoc_get(pm, kbuf, klen, &vp, &vl) == 1 && vl > 0) {
		if (vp[vl] == '\0' && psh_parse_math_elem_num(vp, out))
		    return;
		*out = fj_rt_matheval_scoped(fr, vp, vl);
		return;
	    }
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return;
	}
	if (PM_TYPE(pm->node.flags) != PM_ARRAY) {
	    const char *sp = NULL;
	    size_t sl = 0;
	    unsigned char asc = 0;
	    struct fj_str ch;
	    fj_str_init(&ch);
	    if (psh_pm_scalar_get(pm, &sp, &sl, &asc)) {
		fj_str_slice_raw(fr, sp, sl, asc, idx1, idx1, 1, &ch, 0);
	    } else {
		struct value vbuf;
		char *gs;
		pushheap();
		memset(&vbuf, 0, sizeof(vbuf));
		vbuf.pm = pm;
		vbuf.end = -1;
		gs = getstrvalue(&vbuf);
		if (gs)
		    fj_str_slice_raw(fr, gs, strlen(gs), 0, idx1, idx1, 1, &ch, 0);
		popheap();
	    }
	    if (ch.len > 0) {
		if (!psh_parse_math_elem_num(ch.ptr, out))
		    *out = fj_rt_matheval_scoped(fr, ch.ptr, ch.len);
	    } else {
		out->type = MN_INTEGER;
		out->u.l = 0;
	    }
	    fj_str_free(&ch);
	    return;
	}
	if (psh_num_arr_read(pm, idx1, out)) {
	    if (!v->vals)
		psh_num_arr_acquire(pm, v);
	    return;
	}
	/* Non-numeric element: evaluate via matheval */
	{
	    char **arr = getarrayreadonly(pm);
	    size_t alen = arr ? (size_t)arrlen(arr) : 0;
	    zlong pos = (idx1 < 0) ? ((zlong)alen + idx1) : (idx1 - 1);
	    if (pos >= 0 && (size_t)pos < alen && arr[pos] && arr[pos][0]) {
		*out = fj_rt_matheval_scoped(fr, arr[pos], strlen(arr[pos]));
		return;
	    }
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	}
    }
}

static void
fj_rt_gav_write(struct fj_frame *fr, int gav_idx, zlong idx1, const mnumber *val)
{
    struct psh_num_arr_view *v = &fr->gavs[gav_idx];
    if (v->vals && idx1 >= 1 && (size_t)(idx1 - 1) < v->len) {
	size_t pos = (size_t)(idx1 - 1);
	v->vals[pos] = *val;
	v->tags[pos] = 2;
	if (pos < *v->dirty_lo) *v->dirty_lo = pos;
	if (pos + 1 > *v->dirty_hi) *v->dirty_hi = pos + 1;
	return;
    }
    {
	Param pm = fr->gpms[fr->fn->gav_gpm_idx[gav_idx]];
	if (!pm) pm = fj_ensure_global_param(fr, fr->fn->gav_gpm_idx[gav_idx], PM_ARRAY);
	if (!pm) { fr->err_flag = 1; return; }
	if (PM_TYPE(pm->node.flags) == PM_HASHED) {
	    char kbuf[32], vbuf[64];
	    size_t klen = fj_fmt_zlong(kbuf, idx1), vlen;
	    const char *sp;
	    pushheap();
	    if (val->type & MN_FLOAT) {
		sp = convfloat(val->u.d, 0, PM_EFLOAT, NULL);
		vlen = strlen(sp);
	    } else {
		vlen = fj_fmt_zlong(vbuf, val->u.l);
		sp = vbuf;
	    }
	    if (!psh_pm_assoc_set(pm, kbuf, klen, sp, vlen))
		fr->err_flag = 1;
	    popheap();
	    return;
	}
	if (PM_TYPE(pm->node.flags) != PM_ARRAY) {
	    zerr("assignment to invalid subscript range");
	    fr->err_flag = 1;
	    return;
	}
	if (!psh_num_arr_write(pm, idx1, *val, NULL, NULL, NULL)) {
	    /* Out-of-bounds growth or special array: write via string elem_set */
	    char buf[64];
	    const char *sp;
	    size_t slen;
	    zlong widx = idx1;
	    if (widx < 0) {
		zlong alen = psh_pm_arr_len(pm);
		if (alen + widx >= 0) widx = alen + widx + 1;
	    }
	    pushheap();
	    if (val->type & MN_FLOAT) {
		sp = convfloat(val->u.d, 0, PM_EFLOAT, NULL);
		slen = strlen(sp);
	    } else {
		slen = fj_fmt_zlong(buf, val->u.l);
		sp = buf;
	    }
	    if (!psh_pm_arr_elem_set(pm, widx, sp, slen, 0)) {
		zerr("assignment to invalid subscript range");
		fr->err_flag = 1;
	    }
	    popheap();
	}
	/* Re-acquire view since length/backing may have grown */
	if (!psh_num_arr_acquire(pm, v))
	    memset(v, 0, sizeof(*v));
    }
}

static void
fj_rt_lstr_num(struct fj_frame *fr, int slot, mnumber *out)
{
    const struct fj_str *s = &fr->strs[slot];
    if (!s->len) {
	out->type = MN_INTEGER;
	out->u.l = 0;
	return;
    }
    if (psh_parse_math_elem_num(s->ptr, out))
	return;
    *out = fj_rt_matheval_scoped(fr, s->ptr, s->len);
}

static void
fj_rt_larr_num(struct fj_frame *fr, int slot, zlong idx1, mnumber *out)
{
    const char *p;
    size_t len;
    fj_arr_get_view(&fr->arrs[slot], idx1, &p, &len, NULL);
    if (!len) {
	out->type = MN_INTEGER;
	out->u.l = 0;
	return;
    }
    if (p[len] == '\0' && psh_parse_math_elem_num(p, out))
	return;
    *out = fj_rt_matheval_scoped(fr, p, len);
}

static void
fj_rt_arg_num(struct fj_frame *fr, int idx1, mnumber *out)
{
    int idx = idx1 - 1;
    if (idx < 0 || idx >= fr->argc) {
	out->type = MN_INTEGER;
	out->u.l = 0;
	return;
    }
    {
	const char *p = fr->argv_ptr[fr->arg_off + idx];
	size_t len = fr->argv_len[fr->arg_off + idx];
	if (!len) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return;
	}
	if (p[len] == '\0' && psh_parse_math_elem_num(p, out))
	    return;
	*out = fj_rt_matheval_scoped(fr, p, len);
    }
}

static zlong
fj_rt_garr_len(struct fj_frame *fr, int gpm_idx)
{
    Param pm = fr->gpms[gpm_idx];
    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)))
	return 0;
    if (PM_TYPE(pm->node.flags) == PM_ARRAY ||
	PM_TYPE(pm->node.flags) == PM_HASHED)
	return psh_pm_arr_len(pm);
    {
	const char *p = NULL;
	size_t len = 0;
	unsigned char asc = 0;
	if (psh_pm_scalar_get(pm, &p, &len, &asc)) {
	    if (asc)
		return (zlong)len;
	    {
		zlong out;
		int saved_mb = opts[MULTIBYTE];
		int want_mb = fr->nomultibyte ? 0 : 1;
		int ok;
		if (saved_mb != want_mb) opts[MULTIBYTE] = want_mb;
		ok = psh_fast_param_len(pm, &out);
		if (saved_mb != want_mb) opts[MULTIBYTE] = saved_mb;
		if (ok)
		    return out;
	    }
	    return fj_char_len(fr, p, len, 0);
	}
	{
	    struct fj_str tmp;
	    zlong r;
	    fj_str_init(&tmp);
	    switch (PM_TYPE(pm->node.flags)) {
	    case PM_INTEGER:
		fj_str_append_zlong(&tmp, pm->gsu.i->getfn(pm));
		break;
	    case PM_FFLOAT:
	    case PM_EFLOAT:
		fj_str_append_double(&tmp, pm->gsu.f->getfn(pm), pm->base,
				     PM_TYPE(pm->node.flags));
		break;
	    case PM_SCALAR: {
		const char *s = pm->gsu.s->getfn(pm);
		if (s) fj_str_append_raw(&tmp, s, strlen(s), 0);
		break;
	    }
	    default:
		break;
	    }
	    r = fj_char_len(fr, tmp.ptr, tmp.len, tmp.ascii);
	    fj_str_free(&tmp);
	    return r;
	}
    }
}

static zlong
fj_rt_pow_i(zlong base, zlong exp, struct fj_frame *fr)
{
    zlong res = 1;
    if (exp < 0) {
	zerr("negative exponent in integer power");
	fr->err_flag = 1;
	return 0;
    }
    while (exp > 0) {
	if (exp & 1) res *= base;
	exp >>= 1;
	if (exp) base *= base;
    }
    return res;
}

static double
fj_rt_pow_f(double a, double b, struct fj_frame *fr)
{
    if (a < 0.0 && b != (double)(zlong)b) {
	zerr("imaginary power");
	fr->err_flag = 1;
	return 0.0;
    }
    return psh_math_pow(a, b);
}

static void
fj_rt_call_mfunc(struct fj_frame *fr, int mf_idx, int argc,
		 const mnumber *args, mnumber *out)
{
    MathFunc f = fr->fn->mfuncs[mf_idx];
    if (!f) {
	f = getmathfunc(fr->fn->mfunc_names[mf_idx], 1);
	fr->fn->mfuncs[mf_idx] = f;
    }
    if (!f || (f->flags & (MFF_STR | MFF_USERFUNC)) ||
	argc < f->minargs || (f->maxargs >= 0 && argc > f->maxargs)) {
	zerr("math function error: %s", fr->fn->mfunc_names[mf_idx]);
	fr->err_flag = 1;
	out->type = MN_INTEGER;
	out->u.l = 0;
	return;
    }
    *out = f->nfunc(fr->fn->mfunc_names[mf_idx], argc, (mnumber *)args, f->funcid);
    if (errflag)
	fr->err_flag = 1;
}

static void
fj_rt_divzero(struct fj_frame *fr)
{
    zerr("division by zero");
    fr->err_flag = 1;
    fr->lastval = 1;
}

static void
fj_materialize_borrowed_strs(struct fj_frame *p)
{
    int i;
    for (i = 0; i < p->fn->nstrs; i++) {
	if (p->strs[i].borrowed)
	    fj_str_own(&p->strs[i]);
    }
}

static void
fj_snapshot_frame_args(struct fj_frame *p)
{
    int i;
    if (p->argv_owned || p->argc <= 0)
	return;
    p->argv_owned = (char **)fj_malloc((size_t)p->argc * sizeof(char *));
    p->argv_owned_count = p->argc;
    for (i = 0; i < p->argc; i++) {
	size_t l = p->argv_len[p->arg_off + i];
	char *cp = (char *)fj_malloc(l + 1);
	if (l) memcpy(cp, p->argv_ptr[p->arg_off + i], l);
	cp[l] = '\0';
	p->argv_owned[i] = cp;
    }
    p->argv_ptr = (const char **)p->argv_owned;
    p->argv_len = p->argv_len + p->arg_off;
    p->argv_asc = p->argv_asc + p->arg_off;
    p->arg_off = 0;
}

static void
fj_snapshot_frame_iters(struct fj_frame *p)
{
    int i;
    for (i = 0; i < p->fn->niters; i++) {
	struct fj_for_iter *it = &p->iters_buf[i];
	if (it->garr_borrowed) {
	    size_t k, n = it->garr_len;
	    char **snap = (char **)fj_malloc(n * sizeof(char *));
	    for (k = 0; k < n; k++) {
		const char *s = it->garr_borrowed[k] ? it->garr_borrowed[k] : "";
		size_t sl = strlen(s);
		char *cp = (char *)fj_malloc(sl + 1);
		if (sl) memcpy(cp, s, sl);
		cp[sl] = '\0';
		snap[k] = cp;
	    }
	    it->garr_snap = snap;
	    it->garr_borrowed = NULL;
	}
    }
}

static int
fj_rt_poll_intr(struct fj_frame *fr)
{
    if (PSH_UNLIKELY(queue_front != queue_rear)) {
	struct fj_frame *p;
	int q;
	for (p = fj_active_frame; p; p = p->prev_frame) {
	    if (p->fn->ngavs)
		fj_flush_gavs(p);
	    fj_materialize_borrowed_strs(p);
	    fj_snapshot_frame_args(p);
	    fj_snapshot_frame_iters(p);
	    p->idx_ptr = NULL;
	}
	startparamscope();
	q = queue_signal_level();
	dont_queue_signals();
	restore_queue_signals(q);
	endparamscope();
	for (p = fj_active_frame; p; p = p->prev_frame) {
	    p->fn->gpm_struct_gen = 0;
	    fj_refresh_gpms(p);
	    if (p->fn->ngavs)
		fj_refresh_gavs(p);
	}
    }
    if (errflag || exit_pending) {
	fr->err_flag = 1;
	return 1;
    }
    if (retflag) {
	fr->ret_flag = 1;
	fr->ret_val = lastval;
	return 1;
    }
    if (breaks) {
	fr->err_flag = 1;
	return 1;
    }
    return 0;
}

static int
fj_rt_shift(struct fj_frame *fr, int n)
{
    if (n < 0 || n > fr->argc) {
	fr->lastval = 1;
	return 1;
    }
    fr->arg_off += n;
    fr->argc -= n;
    fr->lastval = 0;
    return 0;
}

/* =========================================================================
 * Runtime Sval Evaluator (Zero-Copy View OR Materialize into fj_str)
 * ========================================================================= */

/* Check whether an sval expression tree directly or transitively reads a
 * specific local string (target_kind==0), local array (1), or global (2). */
static int
fj_sval_uses_slot(const struct fj_sval *svals, const struct fj_tmpl *tmpls,
		  int sv_idx, int target_kind, int target_slot)
{
    const struct fj_sval *sv = &svals[sv_idx];
    switch (sv->kind) {
    case SV_LSTR:
	return (target_kind == 0 && sv->a == target_slot);
    case SV_LARR_LEN:
    case SV_LARR_ELEM:
    case SV_LARR_JOIN:
	return (target_kind == 1 && sv->a == target_slot);
    case SV_GVAR:
    case SV_GARR_LEN:
    case SV_GARR_ELEM:
    case SV_GARR_JOIN:
    case SV_ASSOC_GET_I2:
    case SV_GARR_REVSEARCH_BM:
	return (target_kind == 2 && sv->a == target_slot);
    case SV_ASSOC_GET_S:
	if (target_kind == 2 && sv->a == target_slot)
	    return 1;
	if (fj_sval_uses_slot(svals, tmpls, sv->b, target_kind, target_slot))
	    return 1;
	if ((sv->flags & 1) &&
	    fj_sval_uses_slot(svals, tmpls, sv->c, target_kind, target_slot))
	    return 1;
	return 0;
    case SV_ARG_DEF:
	return fj_sval_uses_slot(svals, tmpls, sv->b, target_kind, target_slot);
    case SV_VAR_DEF:
	return fj_sval_uses_slot(svals, tmpls, sv->a, target_kind, target_slot) ||
	       fj_sval_uses_slot(svals, tmpls, sv->b, target_kind, target_slot);
    case SV_SLEN:
    case SV_MLEN:
    case SV_STR_INDEX:
    case SV_STR_SLICE:
    case SV_TRIM_LSPACE:
    case SV_TRIM_RSPACE:
    case SV_STRIP_PREFIX_LIT:
    case SV_STRIP_SUFFIX_LIT:
    case SV_STRIP_PREFIX_STAR_LIT:
    case SV_STRIP_PREFIX_STAR_LIT_LONG:
    case SV_STRIP_SUFFIX_LIT_STAR:
    case SV_STRIP_SUFFIX_LIT_STAR_LONG:
    case SV_STRIP_SUFFIX_SP:
    case SV_REPL_LIT:
	return fj_sval_uses_slot(svals, tmpls, sv->a, target_kind, target_slot);
    case SV_TMPL: {
	const struct fj_tmpl *tm = &tmpls[sv->a];
	int k;
	for (k = 0; k < tm->nparts; k++) {
	    if (fj_sval_uses_slot(svals, tmpls, tm->parts[k], target_kind, target_slot))
		return 1;
	}
	return 0;
    }
    default:
	return 0;
    }
}

/* Find first/last occurrence of a non-Meta literal lp[0..ll) in metafied p[0..len).
 * Returns byte offset in [0, len - ll], or (size_t)-1 if not found. */
static size_t
fj_find_lit_first(const char *p, size_t len, unsigned char asc,
		  const char *lp, size_t ll)
{
    size_t i;
    if (!ll || ll > len) return (size_t)-1;
    if (asc) {
	if (ll == 1) {
	    const char *hit = (const char *)memchr(p, (unsigned char)lp[0], len);
	    return hit ? (size_t)(hit - p) : (size_t)-1;
	}
	for (i = 0; i + ll <= len; ) {
	    const char *hit = (const char *)memchr(p + i, (unsigned char)lp[0],
						   len - ll - i + 1);
	    if (!hit) return (size_t)-1;
	    i = (size_t)(hit - p);
	    if (memcmp(hit + 1, lp + 1, ll - 1) == 0)
		return i;
	    i++;
	}
	return (size_t)-1;
    }
    for (i = 0; i + ll <= len; ) {
	if ((unsigned char)p[i] == (unsigned char)Meta) {
	    i += (i + 1 < len) ? 2 : 1;
	    continue;
	}
	if (p[i] == lp[0] && (ll == 1 || memcmp(p + i + 1, lp + 1, ll - 1) == 0))
	    return i;
	i++;
    }
    return (size_t)-1;
}

static size_t
fj_find_lit_last(const char *p, size_t len, unsigned char asc,
		 const char *lp, size_t ll)
{
    size_t i;
    if (!ll || ll > len) return (size_t)-1;
    if (asc) {
	i = len - ll + 1;
	while (i > 0) {
	    i--;
	    if (p[i] == lp[0] && (ll == 1 || memcmp(p + i + 1, lp + 1, ll - 1) == 0))
		return i;
	}
	return (size_t)-1;
    }
    {
	size_t last = (size_t)-1;
	for (i = 0; i + ll <= len; ) {
	    if ((unsigned char)p[i] == (unsigned char)Meta) {
		i += (i + 1 < len) ? 2 : 1;
		continue;
	    }
	    if (p[i] == lp[0] && (ll == 1 || memcmp(p + i + 1, lp + 1, ll - 1) == 0))
		last = i;
	    i++;
	}
	return last;
    }
}

static void
fj_eval_sval_into(struct fj_frame *fr, int sv_idx, struct fj_str *dst, int append);
static zlong
fj_rt_slen(struct fj_frame *fr, int sv_idx);

static void
fj_eval_sval_view(struct fj_frame *fr, int sv_idx, struct fj_str *scratch,
		  const char **ptr_out, size_t *len_out, unsigned char *asc_out)
{
    const struct fj_func *fn = fr->fn;
    const struct fj_sval *sv = &fn->svals[sv_idx];

    switch (sv->kind) {
    case SV_LIT:
	*ptr_out = fn->lit_strs[sv->a];
	*len_out = fn->lit_lens[sv->a];
	if (asc_out) *asc_out = fn->lit_asc[sv->a];
	return;

    case SV_LSTR: {
	const struct fj_str *s = &fr->strs[sv->a];
	*ptr_out = s->ptr;
	*len_out = s->len;
	if (asc_out) *asc_out = s->ascii;
	return;
    }

    case SV_ARG: {
	int idx = sv->a - 1;
	if (idx >= 0 && idx < fr->argc) {
	    *ptr_out = fr->argv_ptr[fr->arg_off + idx];
	    *len_out = fr->argv_len[fr->arg_off + idx];
	    if (asc_out) *asc_out = fr->argv_asc[fr->arg_off + idx];
	} else {
	    *ptr_out = "";
	    *len_out = 0;
	    if (asc_out) *asc_out = 1;
	}
	return;
    }

    case SV_ARG_DEF: {
	int idx = sv->a - 1;
	if (idx >= 0 && idx < fr->argc && fr->argv_len[fr->arg_off + idx] > 0) {
	    *ptr_out = fr->argv_ptr[fr->arg_off + idx];
	    *len_out = fr->argv_len[fr->arg_off + idx];
	    if (asc_out) *asc_out = fr->argv_asc[fr->arg_off + idx];
	} else {
	    fj_eval_sval_view(fr, sv->b, scratch, ptr_out, len_out, asc_out);
	}
	return;
    }

    case SV_VAR_DEF: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	fj_eval_sval_view(fr, sv->a, scratch, &p, &len, &asc);
	if (len > 0) {
	    *ptr_out = p;
	    *len_out = len;
	    if (asc_out) *asc_out = asc;
	} else {
	    fj_eval_sval_view(fr, sv->b, scratch, ptr_out, len_out, asc_out);
	}
	return;
    }

    case SV_GVAR: {
	Param pm = fr->gpms[sv->a];
	if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
	    *ptr_out = "";
	    *len_out = 0;
	    if (asc_out) *asc_out = 1;
	    return;
	}
	if (psh_pm_scalar_get(pm, ptr_out, len_out, asc_out))
	    return;
	break; /* format int/float/special into scratch */
    }

    case SV_LARR_ELEM:
	fj_arr_get_view(&fr->arrs[sv->a], fr->tints[sv->b],
			ptr_out, len_out, asc_out);
	return;

    case SV_GARR_ELEM: {
	Param pm = fr->gpms[sv->a];
	zlong idx1 = fr->tints[sv->b];
	if (pm && !(pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
	    if (PM_TYPE(pm->node.flags) == PM_ARRAY) {
		if (psh_pm_arr_elem_get(pm, idx1, ptr_out, len_out, asc_out))
		    return;
	    } else if (PM_TYPE(pm->node.flags) == PM_HASHED) {
		char kbuf[32];
		size_t klen = fj_fmt_zlong(kbuf, idx1);
		if (psh_pm_assoc_get(pm, kbuf, klen, ptr_out, len_out) == 1) {
		    if (asc_out) *asc_out = 0;
		    return;
		}
	    } else {
		const char *sp = NULL;
		size_t sl = 0;
		unsigned char asc = 0;
		if (psh_pm_scalar_get(pm, &sp, &sl, &asc)) {
		    fj_str_slice_raw(fr, sp, sl, asc, idx1, idx1, 1, scratch, 0);
		    *ptr_out = scratch->ptr;
		    *len_out = scratch->len;
		    if (asc_out) *asc_out = scratch->ascii;
		    return;
		}
	    }
	}
	*ptr_out = "";
	*len_out = 0;
	if (asc_out) *asc_out = 1;
	return;
    }

    case SV_ASSOC_GET_I2: {
	Param pm = fr->gpms[sv->a];
	char kbuf[48];
	size_t klen;
	klen = fj_fmt_zlong(kbuf, fr->tints[sv->b]);
	kbuf[klen++] = ',';
	klen += fj_fmt_zlong(kbuf + klen, fr->tints[sv->c]);
	if (pm && psh_pm_assoc_get(pm, kbuf, klen, ptr_out, len_out) == 1) {
	    if (asc_out) *asc_out = 0;
	} else {
	    *ptr_out = "";
	    *len_out = 0;
	    if (asc_out) *asc_out = 1;
	}
	return;
    }

    case SV_TRIM_LSPACE:
    case SV_TRIM_RSPACE: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	fj_eval_sval_view(fr, sv->a, scratch, &p, &len, &asc);
	if (sv->kind == SV_TRIM_LSPACE) {
	    while (len > 0 && (*p == ' ' || *p == '\t' || *p == '\n' ||
			       *p == '\r' || *p == '\v' || *p == '\f')) {
		p++;
		len--;
	    }
	    *ptr_out = p;
	    *len_out = len;
	    if (asc_out) *asc_out = asc;
	    return;
	} else {
	    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
			       p[len - 1] == '\n' || p[len - 1] == '\r' ||
			       p[len - 1] == '\v' || p[len - 1] == '\f') &&
		   !(len >= 2 && (unsigned char)p[len - 2] == (unsigned char)Meta))
		len--;
	    *ptr_out = p;
	    *len_out = len;
	    if (asc_out) *asc_out = asc;
	    return;
	}
    }

    default:
	break;
    }

    fj_eval_sval_into(fr, sv_idx, scratch, 0);
    *ptr_out = scratch->ptr;
    *len_out = scratch->len;
    if (asc_out) *asc_out = scratch->ascii;
}

static void
fj_eval_sval_into(struct fj_frame *fr, int sv_idx, struct fj_str *dst, int append)
{
    const struct fj_func *fn = fr->fn;
    const struct fj_sval *sv = &fn->svals[sv_idx];

    /* General self-aliasing guard: NEVER clobber or mutate dst while reading it! */
    if (dst >= fr->strs && dst < fr->strs + fn->nstrs) {
	int dslot = (int)(dst - fr->strs);
	if (fj_sval_uses_slot(fn->svals, fn->tmpls, sv_idx, 0, dslot)) {
	    struct fj_str tmp;
	    fj_str_init(&tmp);
	    fj_eval_sval_into(fr, sv_idx, &tmp, 0);
	    if (append)
		fj_str_append_raw(dst, tmp.ptr, tmp.len, tmp.ascii);
	    else
		fj_str_set_raw(dst, tmp.ptr, tmp.len, tmp.ascii);
	    fj_str_free(&tmp);
	    return;
	}
    }

    if (!append)
	fj_str_set_raw(dst, "", 0, 1);

    switch (sv->kind) {
    case SV_LIT:
	fj_str_append_raw(dst, fn->lit_strs[sv->a], fn->lit_lens[sv->a],
			  fn->lit_asc[sv->a]);
	return;

    case SV_LSTR:
	fj_str_append_raw(dst, fr->strs[sv->a].ptr, fr->strs[sv->a].len,
			  fr->strs[sv->a].ascii);
	return;

    case SV_LINT:
	fj_str_append_zlong(dst, fr->ints[sv->a]);
	return;

    case SV_LFLT: {
	int fprec = 10;
	int i;
	for (i = 0; i < fn->nlocals; i++) {
	    if (fn->locals[i].kind == LK_FLT && fn->locals[i].slot == sv->a) {
		fprec = fn->locals[i].fprec;
		break;
	    }
	}
	fj_str_append_double(dst, fr->flts[sv->a], fprec, PM_FFLOAT);
	return;
    }

    case SV_TINT:
	fj_str_append_zlong(dst, fr->tints[sv->a]);
	return;

    case SV_TFLT:
	fj_str_append_double(dst, fr->tflts[sv->a], 0, PM_EFLOAT);
	return;

    case SV_TNUM:
	fj_str_append_mnum(dst, fr->tnums[sv->a]);
	return;

    case SV_ARGC:
	fj_str_append_zlong(dst, (zlong)fr->argc);
	return;

    case SV_ARG:
    case SV_ARG_DEF:
    case SV_VAR_DEF:
    case SV_ASSOC_GET_I2: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv_idx, &tmp, &p, &len, &asc);
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_GVAR: {
	Param pm = fr->gpms[sv->a];
	const char *p;
	size_t len;
	unsigned char asc = 0;
	if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)))
	    return;
	if (psh_pm_scalar_get(pm, &p, &len, &asc)) {
	    fj_str_append_raw(dst, p, len, asc);
	    return;
	}
	switch (PM_TYPE(pm->node.flags)) {
	case PM_INTEGER:
	    fj_str_append_zlong(dst, pm->gsu.i->getfn(pm));
	    return;
	case PM_FFLOAT:
	case PM_EFLOAT:
	    fj_str_append_double(dst, pm->gsu.f->getfn(pm), pm->base,
				 PM_TYPE(pm->node.flags));
	    return;
	case PM_SCALAR: {
	    const char *s = pm->gsu.s->getfn(pm);
	    if (s) fj_str_append_raw(dst, s, strlen(s), 0);
	    return;
	}
	default:
	    return;
	}
    }

    case SV_SLEN: {
	fj_str_append_zlong(dst, fj_rt_slen(fr, sv->a));
	return;
    }

    case SV_MLEN: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	fj_str_append_zlong(dst, fj_display_width(fr, p, len, asc));
	fj_str_free(&tmp);
	return;
    }

    case SV_LARR_LEN:
	fj_str_append_zlong(dst, (zlong)fr->arrs[sv->a].len);
	return;

    case SV_GARR_LEN:
	fj_str_append_zlong(dst, fj_rt_garr_len(fr, sv->a));
	return;

    case SV_STR_INDEX: {
	if (fn->svals[sv->a].kind == SV_GVAR) {
	    Param pm = fr->gpms[fn->svals[sv->a].a];
	    zlong idx1 = fr->tints[sv->b];
	    if (pm && !(pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
		if (PM_TYPE(pm->node.flags) == PM_ARRAY) {
		    const char *ep = NULL;
		    size_t el = 0;
		    unsigned char easc = 0;
		    if (psh_pm_arr_elem_get(pm, idx1, &ep, &el, &easc))
			fj_str_append_raw(dst, ep, el, easc);
		    return;
		}
		if (PM_TYPE(pm->node.flags) == PM_HASHED) {
		    char kbuf[32];
		    size_t klen = fj_fmt_zlong(kbuf, idx1);
		    const char *vp = NULL;
		    size_t vl = 0;
		    if (psh_pm_assoc_get(pm, kbuf, klen, &vp, &vl) == 1)
			fj_str_append_raw(dst, vp, vl, 0);
		    return;
		}
		if (PM_TYPE(pm->node.flags) == PM_SCALAR && idx1 != 0) {
		    const char *sp = NULL;
		    size_t sl = 0;
		    unsigned char asc = 0;
		    if (psh_pm_scalar_get(pm, &sp, &sl, &asc)) {
			if (asc) {
			    fj_str_slice_raw(fr, sp, sl, 1, idx1, idx1, 1, dst, append);
			    return;
			}
			{
			    const char *ep = NULL;
			    size_t el = 0;
			    int saved_mb = opts[MULTIBYTE];
			    int want_mb = fr->nomultibyte ? 0 : 1;
			    int ok;
			    if (saved_mb != want_mb) opts[MULTIBYTE] = want_mb;
			    ok = psh_fast_param_elem(pm, idx1, &ep, &el);
			    if (saved_mb != want_mb) opts[MULTIBYTE] = saved_mb;
			    if (ok) {
				if (el)
				    fj_str_append_raw(dst, ep, el,
						      (el == 1 && (unsigned char)ep[0] < 0x80) ? 1 : 0);
				return;
			    }
			}
			fj_str_slice_raw(fr, sp, sl, 0, idx1, idx1, 1, dst, append);
			return;
		    }
		}
	    }
	}
	{
	    const char *p;
	    size_t len;
	    unsigned char asc = 0;
	    struct fj_str tmp;
	    fj_str_init(&tmp);
	    fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	    fj_str_slice_raw(fr, p, len, asc, fr->tints[sv->b], fr->tints[sv->b],
			     1, dst, append);
	    fj_str_free(&tmp);
	}
	return;
    }

    case SV_STR_SLICE: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	fj_str_slice_raw(fr, p, len, asc, fr->tints[sv->b], fr->tints[sv->c],
			 0, dst, append);
	fj_str_free(&tmp);
	return;
    }

    case SV_LARR_ELEM: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	fj_arr_get_view(&fr->arrs[sv->a], fr->tints[sv->b], &p, &len, &asc);
	fj_str_append_raw(dst, p, len, asc);
	return;
    }

    case SV_GARR_ELEM: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	if (psh_pm_arr_elem_get(fr->gpms[sv->a], fr->tints[sv->b], &p, &len, &asc))
	    fj_str_append_raw(dst, p, len, asc);
	return;
    }

    case SV_GARR_REVSEARCH_BM: {
	const struct fj_bmap *bm = &fn->bmaps[sv->c];
	zlong pos = psh_pm_arr_revsearch_bm(fr->gpms[sv->a], fr->tints[sv->b],
					    bm->bits, bm->negated);
	fj_str_append_zlong(dst, pos);
	return;
    }

    case SV_LARR_JOIN:
	fj_arr_join_into(&fr->arrs[sv->a], sv->flags & 1,
			 (sv->flags & 1) ? fr->tints[sv->b] : 1,
			 (sv->flags & 1) ? fr->tints[sv->c] : -1,
			 dst, append);
	return;

    case SV_GARR_JOIN: {
	Param pm = fr->gpms[sv->a];
	const char *slab;
	size_t count;
	if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)) ||
	    PM_TYPE(pm->node.flags) != PM_ARRAY)
	    return;
	if (psh_slab_get_ascii_raw(pm, &slab, &count)) {
	    zlong lo = 0, hi = (zlong)count - 1, i;
	    size_t need;
	    if (!count) return;
	    if (sv->flags & 1) {
		zlong lo1 = fr->tints[sv->b], hi1 = fr->tints[sv->c];
		lo = (lo1 < 0) ? ((zlong)count + lo1) : (lo1 > 0 ? lo1 - 1 : 0);
		hi = (hi1 < 0) ? ((zlong)count + hi1) : (hi1 > 0 ? hi1 - 1 : -1);
		if (lo < 0) lo = 0;
		if (hi >= (zlong)count) hi = (zlong)count - 1;
	    }
	    if (lo <= hi) {
		need = (size_t)(hi - lo + 1);
		if (dst->len + need > dst->cap)
		    fj_str_grow(dst, dst->len + need);
		for (i = lo; i <= hi; i++)
		    dst->ptr[dst->len++] = slab[(size_t)i * 2];
		dst->ptr[dst->len] = '\0';
	    }
	    return;
	}
	{
	    zlong alen = psh_pm_arr_len(pm);
	    char **arr = getarrayreadonly(pm);
	    zlong lo = 0, hi = alen - 1, i;
	    size_t total = 0;
	    char *out;
	    if (!alen || !arr) return;
	    if (sv->flags & 1) {
		zlong lo1 = fr->tints[sv->b], hi1 = fr->tints[sv->c];
		lo = (lo1 < 0) ? (alen + lo1) : (lo1 > 0 ? lo1 - 1 : 0);
		hi = (hi1 < 0) ? (alen + hi1) : (hi1 > 0 ? hi1 - 1 : -1);
		if (lo < 0) lo = 0;
		if (hi >= alen) hi = alen - 1;
	    }
	    if (lo > hi) return;
	    for (i = lo; i <= hi; i++) {
		const char *e = arr[i];
		if (e && e[0])
		    total += e[1] ? strlen(e) : 1;
	    }
	    if (!total) return;
	    if (dst->len + total > dst->cap)
		fj_str_grow(dst, dst->len + total);
	    out = dst->ptr + dst->len;
	    for (i = lo; i <= hi; i++) {
		const char *e = arr[i];
		if (e && e[0]) {
		    if (!e[1]) {
			*out++ = e[0];
		    } else {
			size_t el = strlen(e);
			memcpy(out, e, el);
			out += el;
		    }
		}
	    }
	    dst->len = (size_t)(out - dst->ptr);
	    dst->ptr[dst->len] = '\0';
	    dst->ascii = 0;
	}
	return;
    }

    case SV_TRIM_LSPACE:
    case SV_TRIM_RSPACE: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv_idx, &tmp, &p, &len, &asc);
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_STRIP_PREFIX_LIT: {
	const char *p, *lp = fn->lit_strs[sv->b];
	size_t len, ll = fn->lit_lens[sv->b];
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	if (len >= ll && (ll == 0 || memcmp(p, lp, ll) == 0)) {
	    p += ll;
	    len -= ll;
	}
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_STRIP_SUFFIX_LIT: {
	const char *p, *lp = fn->lit_strs[sv->b];
	size_t len, ll = fn->lit_lens[sv->b];
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	if (len >= ll && (ll == 0 || (memcmp(p + len - ll, lp, ll) == 0 &&
				      !(len > ll && (unsigned char)p[len - ll - 1] == (unsigned char)Meta))))
	    len -= ll;
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_STRIP_PREFIX_STAR_LIT:
    case SV_STRIP_PREFIX_STAR_LIT_LONG: {
	const char *p, *lp = fn->lit_strs[sv->b];
	size_t len, ll = fn->lit_lens[sv->b], pos;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	pos = (sv->kind == SV_STRIP_PREFIX_STAR_LIT)
	    ? fj_find_lit_first(p, len, asc, lp, ll)
	    : fj_find_lit_last(p, len, asc, lp, ll);
	if (pos != (size_t)-1) {
	    p += pos + ll;
	    len -= pos + ll;
	}
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_STRIP_SUFFIX_LIT_STAR:
    case SV_STRIP_SUFFIX_LIT_STAR_LONG: {
	const char *p, *lp = fn->lit_strs[sv->b];
	size_t len, ll = fn->lit_lens[sv->b], pos;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	pos = (sv->kind == SV_STRIP_SUFFIX_LIT_STAR)
	    ? fj_find_lit_last(p, len, asc, lp, ll)
	    : fj_find_lit_first(p, len, asc, lp, ll);
	if (pos != (size_t)-1)
	    len = pos;
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_STRIP_SUFFIX_SP: {
	/* ${probe%[[:space:]]*}: shortest suffix starting with whitespace */
	const char *p;
	size_t len, i;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	i = len;
	while (i > 0) {
	    unsigned char c = (unsigned char)p[i - 1];
	    if ((c == ' ' || c == '\t' || c == '\n' ||
		 c == '\r' || c == '\v' || c == '\f') &&
		!(i >= 2 && (unsigned char)p[i - 2] == (unsigned char)Meta)) {
		len = i - 1;
		break;
	    }
	    i--;
	}
	fj_str_append_raw(dst, p, len, asc);
	fj_str_free(&tmp);
	return;
    }

    case SV_REPL_LIT: {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->a, &tmp, &p, &len, &asc);
	fj_str_replace_lit_into(p, len, asc,
				fn->lit_strs[sv->b], fn->lit_lens[sv->b],
				fn->lit_strs[sv->c], fn->lit_lens[sv->c],
				fn->lit_asc[sv->c], dst, append);
	fj_str_free(&tmp);
	return;
    }

    case SV_ASSOC_GET_S: {
	Param pm = fr->gpms[sv->a];
	const char *kp, *vp;
	size_t klen, vlen;
	struct fj_str tmp;
	fj_str_init(&tmp);
	fj_eval_sval_view(fr, sv->b, &tmp, &kp, &klen, NULL);
	if (pm && psh_pm_assoc_get(pm, kp, klen, &vp, &vlen) == 1 &&
	    (!(sv->flags & 1) || vlen > 0)) {
	    fj_str_append_raw(dst, vp, vlen, 0);
	} else if (sv->flags & 1) {
	    fj_eval_sval_into(fr, sv->c, dst, 1);
	}
	fj_str_free(&tmp);
	return;
    }

    case SV_TMPL: {
	const struct fj_tmpl *tm = &fn->tmpls[sv->a];
	int k;
	for (k = 0; k < tm->nparts; k++)
	    fj_eval_sval_into(fr, tm->parts[k], dst, 1);
	return;
    }
    }
}

/* =========================================================================
 * Runtime Instruction Helpers Called Directly from x86-64 Code
 * ========================================================================= */

static zlong
fj_rt_slen(struct fj_frame *fr, int sv_idx)
{
    const struct fj_sval *sv = &fr->fn->svals[sv_idx];
    if (sv->kind == SV_LSTR) {
	struct fj_str *s = &fr->strs[sv->a];
	if (s->ascii) return (zlong)s->len;
	if (s->clen_nomb == (signed char)fr->nomultibyte)
	    return s->clen_cache;
	if (fj_check_plain_ascii(s->ptr, s->len)) {
	    s->ascii = 1;
	    return (zlong)s->len;
	}
	s->clen_cache = fj_char_len(fr, s->ptr, s->len, 0);
	s->clen_nomb = (signed char)fr->nomultibyte;
	return s->clen_cache;
    }
    if (sv->kind == SV_GVAR)
	return fj_rt_garr_len(fr, sv->a);
    {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
	return fj_char_len(fr, p, len, asc);
    }
}

static zlong
fj_rt_mlen(struct fj_frame *fr, int sv_idx)
{
    const char *p;
    size_t len;
    unsigned char asc = 0;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    return fj_display_width(fr, p, len, asc);
}

static void
fj_rt_assign_lstr(struct fj_frame *fr, int slot, int sv_idx, int flags)
{
    int append = flags & 1;
    int aliased = (flags & 2) != 0;
    struct fj_str *dst = &fr->strs[slot];
    const struct fj_sval *sv = &fr->fn->svals[sv_idx];
    if (fr->idx_ptr == dst->ptr)
	fr->idx_ptr = NULL;
    /* Fast no-op for t="$t" */
    if (!append && sv->kind == SV_LSTR && sv->a == slot)
	return;
    /* Zero-copy read-only borrow for large positional args (`local x="$1"`).
     * argv_ptr lives for the full function invocation and is materialized by
     * fj_materialize_borrowed_strs() before any trap/cold/non-JIT call. */
    if (!append && !aliased && sv->kind == SV_ARG) {
	int idx = sv->a - 1;
	if (idx >= 0 && idx < fr->argc &&
	    fr->argv_len[fr->arg_off + idx] >= FJ_SSO_CAP) {
	    fj_str_set_borrowed(dst, fr->argv_ptr[fr->arg_off + idx],
				fr->argv_len[fr->arg_off + idx],
				fr->argv_asc[fr->arg_off + idx]);
	    return;
	}
    }
    if (aliased) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str, 0);
	if (append)
	    fj_str_append_raw(dst, fr->tmp_str.ptr, fr->tmp_str.len, fr->tmp_str.ascii);
	else
	    fj_str_set_raw(dst, fr->tmp_str.ptr, fr->tmp_str.len, fr->tmp_str.ascii);
	return;
    }
    if (sv->kind == SV_TMPL || sv->kind == SV_REPL_LIT ||
	sv->kind == SV_LARR_JOIN || sv->kind == SV_GARR_JOIN) {
	fj_eval_sval_into(fr, sv_idx, dst, append);
	return;
    }
    {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
	if (append)
	    fj_str_append_raw(dst, p, len, asc);
	else
	    fj_str_set_raw(dst, p, len, asc);
    }
}

static void
fj_rt_assign_gstr(struct fj_frame *fr, int gpm_idx, int sv_idx, int append)
{
    Param pm = fr->gpms[gpm_idx];
    const char *p;
    size_t len;
    unsigned char asc = 0;
    if (fr->idx_ptr && pm && PM_TYPE(pm->node.flags) == PM_SCALAR &&
	pm->u.str == fr->idx_ptr)
	fr->idx_ptr = NULL;
    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD))) {
	pm = fj_ensure_global_param(fr, gpm_idx, PM_SCALAR);
	if (!pm) return;
    }
    if (pm->node.flags & (PM_READONLY | PM_RESTRICTED)) {
	zerr("read-only variable: %s", pm->node.nam);
	fr->err_flag = 1;
	return;
    }
    /* Fast path: global int/float assigned or += incremented from sval */
    if (PM_TYPE(pm->node.flags) == PM_INTEGER ||
	PM_TYPE(pm->node.flags) == PM_FFLOAT ||
	PM_TYPE(pm->node.flags) == PM_EFLOAT) {
	const struct fj_sval *sv = &fr->fn->svals[sv_idx];
	mnumber mn;
	if (sv->kind == SV_LINT) {
	    mn.type = MN_INTEGER;
	    mn.u.l = fr->ints[sv->a];
	} else if (sv->kind == SV_LFLT) {
	    mn.type = MN_FLOAT;
	    mn.u.d = fr->flts[sv->a];
	} else if (sv->kind == SV_TINT) {
	    mn.type = MN_INTEGER;
	    mn.u.l = fr->tints[sv->a];
	} else if (sv->kind == SV_TFLT) {
	    mn.type = MN_FLOAT;
	    mn.u.d = fr->tflts[sv->a];
	} else if (sv->kind == SV_TNUM) {
	    mn = fr->tnums[sv->a];
	} else if (sv->kind == SV_GARR_REVSEARCH_BM) {
	    const struct fj_bmap *bm = &fr->fn->bmaps[sv->c];
	    mn.type = MN_INTEGER;
	    mn.u.l = psh_pm_arr_revsearch_bm(fr->gpms[sv->a], fr->tints[sv->b],
					     bm->bits, bm->negated);
	} else {
	    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
	    if (len == 0) {
		mn.type = MN_INTEGER;
		mn.u.l = 0;
	    } else if (!(p[len] == '\0' && psh_parse_math_elem_num(p, &mn))) {
		mn = fj_rt_matheval_scoped(fr, p, len);
	    }
	}
	if (append) {
	    mnumber cur;
	    fj_rt_gpm_read_num(fr, gpm_idx, &cur);
	    if ((cur.type & MN_FLOAT) || (mn.type & MN_FLOAT)) {
		double a = (cur.type & MN_FLOAT) ? cur.u.d : (double)cur.u.l;
		double b = (mn.type & MN_FLOAT) ? mn.u.d : (double)mn.u.l;
		mn.type = MN_FLOAT;
		mn.u.d = a + b;
	    } else {
		mn.type = MN_INTEGER;
		mn.u.l = cur.u.l + mn.u.l;
	    }
	}
	fj_rt_gpm_write_num(fr, gpm_idx, &mn);
	return;
    }

    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    /* O(1) self-aliasing guard (only needed when source could point into pm->u.str!) */
    {
	uint8_t sk = fr->fn->svals[sv_idx].kind;
	if (sk != SV_LIT && sk != SV_LSTR && sk != SV_LINT && sk != SV_LFLT &&
	    sk != SV_ARG && sk != SV_TINT && sk != SV_TFLT && sk != SV_TNUM &&
	    PM_TYPE(pm->node.flags) == PM_SCALAR && pm->u.str) {
	    const char *cp = NULL;
	    size_t clen = 0;
	    if (psh_pm_scalar_get(pm, &cp, &clen, NULL) &&
		p >= cp && p <= cp + clen) {
		fj_str_set_raw(&fr->tmp_str2, p, len, asc);
		p = fr->tmp_str2.ptr;
		len = fr->tmp_str2.len;
		asc = fr->tmp_str2.ascii;
	    }
	}
    }
    if (append) {
	if (!psh_pm_scalar_append(pm, p, len, asc)) {
	    const char *old = pm->gsu.s->getfn(pm);
	    size_t olen = old ? strlen(old) : 0;
	    char *ns = (char *)zalloc(olen + len + 1);
	    if (olen) memcpy(ns, old, olen);
	    if (len) memcpy(ns + olen, p, len);
	    ns[olen + len] = '\0';
	    pm->gsu.s->setfn(pm, ns);
	}
    } else {
	if (!psh_pm_scalar_set(pm, p, len, asc)) {
	    char *ns = (char *)zalloc(len + 1);
	    if (len) memcpy(ns, p, len);
	    ns[len] = '\0';
	    pm->gsu.s->setfn(pm, ns);
	}
    }
}

static void
fj_rt_assign_lint_sval(struct fj_frame *fr, int slot, int sv_idx)
{
    const struct fj_sval *sv = &fr->fn->svals[sv_idx];
    const char *p;
    size_t len;
    mnumber mn;

    if (sv->kind == SV_LINT) { fr->ints[slot] = fr->ints[sv->a]; return; }
    if (sv->kind == SV_LFLT) { fr->ints[slot] = (zlong)fr->flts[sv->a]; return; }
    if (sv->kind == SV_TINT) { fr->ints[slot] = fr->tints[sv->a]; return; }
    if (sv->kind == SV_TFLT) { fr->ints[slot] = (zlong)fr->tflts[sv->a]; return; }
    if (sv->kind == SV_TNUM) {
	fr->ints[slot] = (fr->tnums[sv->a].type & MN_FLOAT)
	    ? (zlong)fr->tnums[sv->a].u.d : fr->tnums[sv->a].u.l;
	return;
    }
    if (sv->kind == SV_LARR_LEN) { fr->ints[slot] = (zlong)fr->arrs[sv->a].len; return; }
    if (sv->kind == SV_GARR_LEN) { fr->ints[slot] = fj_rt_garr_len(fr, sv->a); return; }
    if (sv->kind == SV_ARGC) { fr->ints[slot] = (zlong)fr->argc; return; }
    if (sv->kind == SV_SLEN) { fr->ints[slot] = fj_rt_slen(fr, sv->a); return; }
    if (sv->kind == SV_MLEN) { fr->ints[slot] = fj_rt_mlen(fr, sv->a); return; }
    if (sv->kind == SV_GARR_REVSEARCH_BM) {
	const struct fj_bmap *bm = &fr->fn->bmaps[sv->c];
	fr->ints[slot] = psh_pm_arr_revsearch_bm(fr->gpms[sv->a], fr->tints[sv->b],
						 bm->bits, bm->negated);
	return;
    }

    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, NULL);
    if (!len) {
	fr->ints[slot] = 0;
	return;
    }
    if (p[len] == '\0' && psh_parse_math_elem_num(p, &mn)) {
	fr->ints[slot] = (mn.type & MN_FLOAT) ? (zlong)mn.u.d : mn.u.l;
	return;
    }
    mn = fj_rt_matheval_scoped(fr, p, len);
    fr->ints[slot] = (mn.type & MN_FLOAT) ? (zlong)mn.u.d : mn.u.l;
}

static void
fj_rt_assign_lflt_sval(struct fj_frame *fr, int slot, int sv_idx)
{
    const struct fj_sval *sv = &fr->fn->svals[sv_idx];
    const char *p;
    size_t len;
    mnumber mn;

    if (sv->kind == SV_LFLT) { fr->flts[slot] = fr->flts[sv->a]; return; }
    if (sv->kind == SV_LINT) { fr->flts[slot] = (double)fr->ints[sv->a]; return; }
    if (sv->kind == SV_TFLT) { fr->flts[slot] = fr->tflts[sv->a]; return; }
    if (sv->kind == SV_TINT) { fr->flts[slot] = (double)fr->tints[sv->a]; return; }
    if (sv->kind == SV_TNUM) {
	fr->flts[slot] = (fr->tnums[sv->a].type & MN_FLOAT)
	    ? fr->tnums[sv->a].u.d : (double)fr->tnums[sv->a].u.l;
	return;
    }
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, NULL);
    if (!len) {
	fr->flts[slot] = 0.0;
	return;
    }
    if (p[len] == '\0' && psh_parse_math_elem_num(p, &mn)) {
	fr->flts[slot] = (mn.type & MN_FLOAT) ? mn.u.d : (double)mn.u.l;
	return;
    }
    mn = fj_rt_matheval_scoped(fr, p, len);
    fr->flts[slot] = (mn.type & MN_FLOAT) ? mn.u.d : (double)mn.u.l;
}

static void
fj_rt_larr_clear(struct fj_frame *fr, int slot)
{
    fj_arr_clear(&fr->arrs[slot]);
}

static void
fj_rt_larr_push(struct fj_frame *fr, int slot, int sv_idx)
{
    const char *p;
    size_t len;
    unsigned char asc = 0;
    if (fj_sval_uses_slot(fr->fn->svals, fr->fn->tmpls, sv_idx, 1, slot)) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str2, 0);
	fj_arr_push_raw(&fr->arrs[slot], fr->tmp_str2.ptr, fr->tmp_str2.len,
			fr->tmp_str2.ascii);
	return;
    }
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    fj_arr_push_raw(&fr->arrs[slot], p, len, asc);
}

static void
fj_rt_larr_elem(struct fj_frame *fr, int slot, int sv_idx, int tint_idx, int flags)
{
    int append = flags & 1;
    int aliased = (flags & 2) != 0;
    struct fj_str *dst;
    if (aliased) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str, 0);
	dst = fj_arr_elem_slot(&fr->arrs[slot], fr->tints[tint_idx]);
	if (!dst) {
	    zerr("assignment to invalid subscript range");
	    fr->err_flag = 1;
	    return;
	}
	if (append)
	    fj_str_append_raw(dst, fr->tmp_str.ptr, fr->tmp_str.len, fr->tmp_str.ascii);
	else
	    fj_str_set_raw(dst, fr->tmp_str.ptr, fr->tmp_str.len, fr->tmp_str.ascii);
	return;
    }
    dst = fj_arr_elem_slot(&fr->arrs[slot], fr->tints[tint_idx]);
    if (!dst) {
	zerr("assignment to invalid subscript range");
	fr->err_flag = 1;
	return;
    }
    /* Direct template append into bins[t] with ZERO intermediate buffer! */
    if (fr->fn->svals[sv_idx].kind == SV_TMPL) {
	fj_eval_sval_into(fr, sv_idx, dst, append);
	return;
    }
    {
	const char *p;
	size_t len;
	unsigned char asc = 0;
	fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
	if (append)
	    fj_str_append_raw(dst, p, len, asc);
	else
	    fj_str_set_raw(dst, p, len, asc);
    }
}

static void
fj_rt_larr_charsplit(struct fj_frame *fr, int slot, int sv_idx, int quoted)
{
    const char *p;
    size_t len;
    unsigned char asc = 0;
    if (fj_sval_uses_slot(fr->fn->svals, fr->fn->tmpls, sv_idx, 1, slot)) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str2, 0);
	fj_arr_set_charsplit_raw(&fr->arrs[slot], fr->tmp_str2.ptr,
				 fr->tmp_str2.len, fr->tmp_str2.ascii, fr->nomultibyte);
	if (quoted && fr->tmp_str2.len == 0)
	    fj_arr_push_raw(&fr->arrs[slot], "", 0, 1);
	return;
    }
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    fj_arr_set_charsplit_raw(&fr->arrs[slot], p, len, asc, fr->nomultibyte);
    if (quoted && len == 0)
	fj_arr_push_raw(&fr->arrs[slot], "", 0, 1);
}

static void
fj_rt_larr_linesplit(struct fj_frame *fr, int slot, int sv_idx)
{
    const char *p;
    size_t len;
    unsigned char asc = 0;
    if (fj_sval_uses_slot(fr->fn->svals, fr->fn->tmpls, sv_idx, 1, slot)) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str2, 0);
	fj_arr_set_linesplit_raw(&fr->arrs[slot], fr->tmp_str2.ptr,
				 fr->tmp_str2.len, fr->tmp_str2.ascii);
	return;
    }
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    fj_arr_set_linesplit_raw(&fr->arrs[slot], p, len, asc);
}

static void
fj_rt_larr_pparams(struct fj_frame *fr, int slot)
{
    int i;
    fj_arr_clear(&fr->arrs[slot]);
    for (i = 0; i < fr->argc; i++)
	fj_arr_push_raw(&fr->arrs[slot], fr->argv_ptr[fr->arg_off + i],
			fr->argv_len[fr->arg_off + i],
			fr->argv_asc[fr->arg_off + i]);
}

static void
fj_rt_garr_clear(struct fj_frame *fr, int gpm_idx)
{
    Param pm = fr->gpms[gpm_idx];
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_ARRAY);
    if (!pm) return;
    if (PM_TYPE(pm->node.flags) == PM_HASHED) {
	if (!psh_pm_assoc_clear(pm))
	    pm->gsu.h->setfn(pm, newparamtable(17, pm->node.nam));
	return;
    }
    if (PM_TYPE(pm->node.flags) != PM_ARRAY ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED))) {
	char **empty = (char **)zalloc(sizeof(char *));
	*empty = NULL;
	if (!setaparam(pm->node.nam, empty)) {
	    fr->err_flag = 1;
	} else {
	    psh_param_struct_gen++;
	    fr->gpms[gpm_idx] = (Param)paramtab->getnode(paramtab, fr->fn->gpm_meta[gpm_idx].name);
	    if (fr->fn->ngavs) fj_refresh_gavs(fr);
	}
	return;
    }
    if (!psh_pm_arr_clear(pm)) {
	char **empty = (char **)zalloc(sizeof(char *));
	*empty = NULL;
	pm->gsu.a->setfn(pm, empty);
    }
    if (fr->fn->ngavs) fj_refresh_gavs(fr);
}

static void
fj_rt_garr_push(struct fj_frame *fr, int gpm_idx, int sv_idx)
{
    Param pm = fr->gpms[gpm_idx];
    const char *p;
    size_t len;
    unsigned char asc = 0;
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_ARRAY);
    if (!pm) return;
    if (fj_sval_uses_slot(fr->fn->svals, fr->fn->tmpls, sv_idx, 2, gpm_idx)) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str2, 0);
	p = fr->tmp_str2.ptr;
	len = fr->tmp_str2.len;
	asc = fr->tmp_str2.ascii;
    } else {
	fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    }
    if (PM_TYPE(pm->node.flags) == PM_HASHED) {
	zerr("bad set of key/value pairs for associative array");
	fr->err_flag = 1;
	return;
    }
    if (PM_TYPE(pm->node.flags) != PM_ARRAY) {
	char **na = (char **)zalloc(3 * sizeof(char *));
	const char *sp = NULL;
	size_t sl = 0;
	if (!(pm->node.flags & (PM_UNSET | PM_AUTOLOAD)) &&
	    psh_pm_scalar_get(pm, &sp, &sl, NULL)) {
	    na[0] = (char *)zalloc(sl + 1);
	    if (sl) memcpy(na[0], sp, sl);
	    na[0][sl] = '\0';
	    na[1] = (char *)zalloc(len + 1);
	    if (len) memcpy(na[1], p, len);
	    na[1][len] = '\0';
	    na[2] = NULL;
	} else {
	    na[0] = (char *)zalloc(len + 1);
	    if (len) memcpy(na[0], p, len);
	    na[0][len] = '\0';
	    na[1] = NULL;
	}
	if (!setaparam(pm->node.nam, na)) {
	    fr->err_flag = 1;
	} else {
	    psh_param_struct_gen++;
	    fr->gpms[gpm_idx] = (Param)paramtab->getnode(paramtab, fr->fn->gpm_meta[gpm_idx].name);
	    if (fr->fn->ngavs) fj_refresh_gavs(fr);
	}
	return;
    }
    if (!psh_pm_arr_push(pm, p, len)) {
	char **old = getarrayreadonly(pm);
	size_t olen = old ? (size_t)arrlen(old) : 0, i;
	char **na = (char **)zalloc((olen + 2) * sizeof(char *));
	for (i = 0; i < olen; i++) na[i] = ztrdup(old[i]);
	na[olen] = (char *)zalloc(len + 1);
	if (len) memcpy(na[olen], p, len);
	na[olen][len] = '\0';
	na[olen + 1] = NULL;
	pm->gsu.a->setfn(pm, na);
    }
    if (fr->fn->ngavs) fj_refresh_gavs(fr);
}

static void
fj_rt_garr_elem(struct fj_frame *fr, int gpm_idx, int sv_idx, int tint_idx, int append)
{
    Param pm = fr->gpms[gpm_idx];
    const char *p;
    size_t len;
    unsigned char asc = 0;
    zlong idx1 = fr->tints[tint_idx];
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_ARRAY);
    if (!pm) return;
    if (fj_sval_uses_slot(fr->fn->svals, fr->fn->tmpls, sv_idx, 2, gpm_idx)) {
	fj_eval_sval_into(fr, sv_idx, &fr->tmp_str2, 0);
	p = fr->tmp_str2.ptr;
	len = fr->tmp_str2.len;
	asc = fr->tmp_str2.ascii;
    } else {
	fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    }
    if (PM_TYPE(pm->node.flags) == PM_HASHED) {
	char kbuf[32];
	size_t klen = fj_fmt_zlong(kbuf, idx1);
	if (append) {
	    const char *op = NULL;
	    size_t ol = 0;
	    if (psh_pm_assoc_get(pm, kbuf, klen, &op, &ol) == 1 && ol > 0) {
		struct fj_str cat;
		fj_str_init(&cat);
		fj_str_set_raw(&cat, op, ol, 0);
		fj_str_append_raw(&cat, p, len, asc);
		if (!psh_pm_assoc_set(pm, kbuf, klen, cat.ptr, cat.len))
		    fr->err_flag = 1;
		fj_str_free(&cat);
		return;
	    }
	}
	if (!psh_pm_assoc_set(pm, kbuf, klen, p, len))
	    fr->err_flag = 1;
	return;
    }
    if (PM_TYPE(pm->node.flags) == PM_ARRAY && idx1 < 0) {
	zlong alen = psh_pm_arr_len(pm);
	if (alen + idx1 >= 0) idx1 = alen + idx1 + 1;
    }
    if (!psh_pm_arr_elem_set(pm, idx1, p, len, append)) {
	zerr("assignment to invalid subscript range");
	fr->err_flag = 1;
    }
    if (fr->fn->ngavs) fj_refresh_gavs(fr);
}

static void
fj_rt_garr_charsplit(struct fj_frame *fr, int gpm_idx, int sv_idx, int quoted)
{
    struct fj_arr tmp;
    Param pm = fr->gpms[gpm_idx];
    const char *p;
    size_t len;
    unsigned char asc = 0;
    size_t i;
    char **na;
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_ARRAY);
    if (!pm) return;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    /* Slab-backed fast path (2 allocations instead of len+1, plus O(1) arrlen cache). */
    if (len > 0 &&
	!(pm->node.flags & (PM_UNSET | PM_READONLY | PM_RESTRICTED |
			    PM_SPECIAL | PM_TIED | PM_EXPORTED | PM_UNIQUE |
			    PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
			    PM_LOWER | PM_UPPER | PM_NAMEDDIR)) &&
	((PM_TYPE(pm->node.flags) == PM_ARRAY && pm->gsu.a == &stdarray_gsu) ||
	 (PM_TYPE(pm->node.flags) == PM_SCALAR && pm->gsu.s == &stdscalar_gsu))) {
	int saved_mb = opts[MULTIBYTE];
	int want_mb = fr->nomultibyte ? 0 : 1;
	int ok;
	if (saved_mb != want_mb) opts[MULTIBYTE] = want_mb;
	ok = psh_fast_assign_charsplit(NULL, pm->node.nam, p, len);
	if (saved_mb != want_mb) opts[MULTIBYTE] = saved_mb;
	if (ok) {
	    if (fr->fn->ngavs) fj_refresh_gavs(fr);
	    return;
	}
    }
    fj_arr_init(&tmp);
    fj_arr_set_charsplit_raw(&tmp, p, len, asc, fr->nomultibyte);
    if (quoted && len == 0)
	fj_arr_push_raw(&tmp, "", 0, 1);
    na = (char **)zalloc((tmp.len + 1) * sizeof(char *));
    for (i = 0; i < tmp.len; i++) {
	const char *ep;
	size_t el;
	fj_arr_get_view(&tmp, (zlong)(i + 1), &ep, &el, NULL);
	na[i] = (char *)zalloc(el + 1);
	if (el) memcpy(na[i], ep, el);
	na[i][el] = '\0';
    }
    na[tmp.len] = NULL;
    fj_arr_free(&tmp);
    if (PM_TYPE(pm->node.flags) != PM_ARRAY ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED))) {
	if (!setaparam(pm->node.nam, na)) {
	    fr->err_flag = 1;
	} else {
	    psh_param_struct_gen++;
	    fr->gpms[gpm_idx] = (Param)paramtab->getnode(paramtab, fr->fn->gpm_meta[gpm_idx].name);
	    if (fr->fn->ngavs) fj_refresh_gavs(fr);
	}
	return;
    }
    pm->gsu.a->setfn(pm, na);
    if (fr->fn->ngavs) fj_refresh_gavs(fr);
}

static void
fj_rt_assoc_clear(struct fj_frame *fr, int gpm_idx)
{
    Param pm = fr->gpms[gpm_idx];
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_HASHED);
    if (!pm) return;
    if (!psh_pm_assoc_clear(pm)) {
	if (PM_TYPE(pm->node.flags) == PM_HASHED)
	    pm->gsu.h->setfn(pm, newparamtable(17, pm->node.nam));
    }
}

static void
fj_rt_assoc_set_i2(struct fj_frame *fr, int gpm_idx, int sv_idx, int tx, int ty)
{
    Param pm = fr->gpms[gpm_idx];
    char kbuf[48];
    size_t klen;
    const char *vp;
    size_t vlen;
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_HASHED);
    if (!pm) return;
    klen = fj_fmt_zlong(kbuf, fr->tints[tx]);
    kbuf[klen++] = ',';
    klen += fj_fmt_zlong(kbuf + klen, fr->tints[ty]);
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &vp, &vlen, NULL);
    if (!psh_pm_assoc_set(pm, kbuf, klen, vp, vlen)) {
	zerr("cannot assign associative element");
	fr->err_flag = 1;
    }
}

static void
fj_rt_assoc_set_s(struct fj_frame *fr, int gpm_idx, int sv_idx, int ksv_idx)
{
    Param pm = fr->gpms[gpm_idx];
    const char *kp, *vp;
    size_t klen, vlen;
    if (!pm) pm = fj_ensure_global_param(fr, gpm_idx, PM_HASHED);
    if (!pm) return;
    fj_eval_sval_view(fr, ksv_idx, &fr->tmp_str, &kp, &klen, NULL);
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str2, &vp, &vlen, NULL);
    if (!psh_pm_assoc_set(pm, kp, klen, vp, vlen)) {
	zerr("cannot assign associative element");
	fr->err_flag = 1;
    }
}

static void
fj_rt_assoc_has_i2(struct fj_frame *fr, int gpm_idx, int tx, int ty)
{
    Param pm = fr->gpms[gpm_idx];
    char kbuf[48];
    size_t klen;
    const char *vp;
    size_t vlen;
    klen = fj_fmt_zlong(kbuf, fr->tints[tx]);
    kbuf[klen++] = ',';
    klen += fj_fmt_zlong(kbuf + klen, fr->tints[ty]);
    if (pm && psh_pm_assoc_get(pm, kbuf, klen, &vp, &vlen) == 1 && vlen > 0)
	fr->lastval = 0;
    else
	fr->lastval = 1;
}

static void
fj_rt_cond_nonempty(struct fj_frame *fr, int sv_idx, int negate)
{
    const char *p;
    size_t len;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, NULL);
    fr->lastval = ((len > 0) ^ (negate != 0)) ? 0 : 1;
}

static void
fj_rt_cond_streq(struct fj_frame *fr, int lsv, int rsv, int negate)
{
    const char *lp, *rp;
    size_t ll, rl;
    int eq;
    fj_eval_sval_view(fr, lsv, &fr->tmp_str, &lp, &ll, NULL);
    fj_eval_sval_view(fr, rsv, &fr->tmp_str2, &rp, &rl, NULL);
    eq = (ll == rl && (ll == 0 || memcmp(lp, rp, ll) == 0));
    fr->lastval = (eq ^ (negate != 0)) ? 0 : 1;
}

static void
fj_rt_cond_bmap(struct fj_frame *fr, int sv_idx, int bm_idx, int negate)
{
    const char *p;
    size_t len;
    unsigned char asc = 0;
    int m;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    m = fj_bmap_match_raw(fr, &fr->fn->bmaps[bm_idx], p, len, asc);
    fr->lastval = (m ^ (negate != 0)) ? 0 : 1;
}

static void
fj_rt_cond_prefix_dyn(struct fj_frame *fr, int sv_idx, int psv_idx, int negate)
{
    const char *sp, *pp;
    size_t sl, pl;
    int m;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &sp, &sl, NULL);
    fj_eval_sval_view(fr, psv_idx, &fr->tmp_str2, &pp, &pl, NULL);
    m = (sl >= pl && (pl == 0 || memcmp(sp, pp, pl) == 0));
    fr->lastval = (m ^ (negate != 0)) ? 0 : 1;
}

struct fj_pat_cache_entry {
    char *pat_str;
    Patprog prog;
    int extglob;
    int nomb;
};
static struct fj_pat_cache_entry fj_pat_cache[4];
static unsigned fj_pat_cache_next = 0;

static void
fj_rt_cond_pat_var(struct fj_frame *fr, int sv_idx, int gpm_idx, int negate)
{
    Param pm = fr->gpms[gpm_idx];
    const char *pat_p = NULL, *val_p = NULL;
    size_t pat_l = 0, val_l = 0;
    int extg = fr->fn->opt_extendedglob ? 1 : (isset(EXTENDEDGLOB) ? 1 : 0);
    int nomb = fr->nomultibyte ? 1 : 0;
    Patprog prog = NULL;
    int i, m = 0;

    if (!pm || !psh_pm_scalar_get(pm, &pat_p, &pat_l, NULL)) {
	fr->lastval = negate ? 0 : 1;
	return;
    }
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &val_p, &val_l, NULL);

    for (i = 0; i < 4; i++) {
	if (fj_pat_cache[i].prog &&
	    fj_pat_cache[i].extglob == extg &&
	    fj_pat_cache[i].nomb == nomb &&
	    fj_pat_cache[i].pat_str &&
	    strcmp(fj_pat_cache[i].pat_str, pat_p) == 0) {
	    prog = fj_pat_cache[i].prog;
	    break;
	}
    }
    if (!prog) {
	int saved_eg = opts[EXTENDEDGLOB], saved_mb = opts[MULTIBYTE];
	char *pdup;
	pushheap();
	opts[EXTENDEDGLOB] = extg;
	opts[MULTIBYTE] = nomb ? 0 : 1;
	pdup = dupstrpfx(pat_p, pat_l);
	tokenize(pdup);
	prog = patcompile(pdup, PAT_ZDUP, NULL);
	opts[EXTENDEDGLOB] = saved_eg;
	opts[MULTIBYTE] = saved_mb;
	popheap();
	if (prog) {
	    unsigned slot = (fj_pat_cache_next++) & 3U;
	    free(fj_pat_cache[slot].pat_str);
	    if (fj_pat_cache[slot].prog)
		freepatprog(fj_pat_cache[slot].prog);
	    fj_pat_cache[slot].pat_str = strdup(pat_p);
	    fj_pat_cache[slot].prog = prog;
	    fj_pat_cache[slot].extglob = extg;
	    fj_pat_cache[slot].nomb = nomb;
	}
    }
    if (prog) {
	int saved_mb = opts[MULTIBYTE];
	opts[MULTIBYTE] = nomb ? 0 : 1;
	if (val_p[val_l] == '\0') {
	    m = pattry(prog, (char *)val_p);
	} else {
	    pushheap();
	    m = pattry(prog, dupstrpfx(val_p, val_l));
	    popheap();
	}
	opts[MULTIBYTE] = saved_mb;
    }
    fr->lastval = (m ^ (negate != 0)) ? 0 : 1;
}

static void
fj_rt_case_eval(struct fj_frame *fr, int sv_idx)
{
    const char *p;
    size_t len;
    unsigned char asc = 0;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, &asc);
    fj_str_set_raw(&fr->case_str, p, len, asc);
}

static int
fj_rt_case_match_lit(struct fj_frame *fr, int lit_idx)
{
    size_t ll = fr->fn->lit_lens[lit_idx];
    if (fr->case_str.len != ll) return 0;
    return ll == 0 || memcmp(fr->case_str.ptr, fr->fn->lit_strs[lit_idx], ll) == 0;
}

static int
fj_rt_case_match_bmap(struct fj_frame *fr, int bm_idx)
{
    return fj_bmap_match_raw(fr, &fr->fn->bmaps[bm_idx],
			     fr->case_str.ptr, fr->case_str.len,
			     fr->case_str.ascii);
}

static void
fj_rt_printf_ord(struct fj_frame *fr, int dst_slot, int sv_idx, int dst_kind)
{
    const char *p;
    size_t len;
    unsigned char b = 0;
    fj_eval_sval_view(fr, sv_idx, &fr->tmp_str, &p, &len, NULL);
    if (len > 0) {
	if (p[0] == Meta && len >= 2)
	    b = (unsigned char)(p[1] ^ 32);
	else
	    b = (unsigned char)p[0];
    }
    if (dst_kind == 0) {
	fr->ints[dst_slot] = (zlong)b;
    } else if (dst_kind == 1) {
	char buf[16];
	size_t n = fj_fmt_zlong(buf, (zlong)b);
	fj_str_set_raw(&fr->strs[dst_slot], buf, n, 1);
    } else {
	mnumber mn;
	mn.type = MN_INTEGER;
	mn.u.l = (zlong)b;
	fj_rt_gpm_write_num(fr, dst_slot, &mn);
    }
    fr->lastval = 0;
}

static void
fj_rt_printf_pcthex(struct fj_frame *fr, int dst_slot, int src_sv, int dst_kind)
{
    static const char hex[] = "0123456789ABCDEF";
    const struct fj_sval *sv = &fr->fn->svals[src_sv];
    zlong v = 0;
    char buf[32];
    size_t n;

    if (sv->kind == SV_LINT) {
	v = fr->ints[sv->a];
    } else {
	const char *p;
	size_t len;
	mnumber mn;
	fj_eval_sval_view(fr, src_sv, &fr->tmp_str, &p, &len, NULL);
	if (len && p[len] == '\0' && psh_parse_math_elem_num(p, &mn))
	    v = (mn.type & MN_FLOAT) ? (zlong)mn.u.d : mn.u.l;
    }
    if (v >= 0 && v <= 255) {
	buf[0] = '%';
	buf[1] = hex[(v >> 4) & 15];
	buf[2] = hex[v & 15];
	buf[3] = '\0';
	n = 3;
    } else {
	n = (size_t)snprintf(buf, sizeof(buf), "%%%02llX",
			     (unsigned long long)(uint64_t)v);
    }
    if (dst_kind == 1) {
	if (fr->idx_ptr == fr->strs[dst_slot].ptr)
	    fr->idx_ptr = NULL;
	fj_str_set_raw(&fr->strs[dst_slot], buf, n, 1);
    } else {
	Param pm = fr->gpms[dst_slot];
	if (fr->idx_ptr && pm && PM_TYPE(pm->node.flags) == PM_SCALAR &&
	    pm->u.str == fr->idx_ptr)
	    fr->idx_ptr = NULL;
	if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)))
	    pm = fj_ensure_global_param(fr, dst_slot, PM_SCALAR);
	if (!pm) return;
	if (pm->node.flags & (PM_READONLY | PM_RESTRICTED)) {
	    zerr("read-only variable: %s", pm->node.nam);
	    fr->err_flag = 1;
	    return;
	}
	if (PM_TYPE(pm->node.flags) == PM_SCALAR) {
	    if (!psh_pm_scalar_set(pm, buf, n, 1))
		pm->gsu.s->setfn(pm, ztrdup(buf));
	} else {
	    mnumber mn = fj_rt_matheval_scoped(fr, buf, n);
	    fj_rt_gpm_write_num(fr, dst_slot, &mn);
	}
    }
    fr->lastval = 0;
}

static int
fj_fn_writes_global_name_r(const struct fj_func *fn, const char *name,
			   size_t nlen, int depth)
{
    int i;
    if (!fn || fn->reads_unknown_globals || fn->cold_writes_unknown)
	return 1;
    for (i = 0; i < fn->ngpms; i++) {
	if (fn->gpm_meta[i].is_written &&
	    fn->gpm_meta[i].nlen == nlen &&
	    memcmp(fn->gpm_meta[i].name, name, nlen) == 0)
	    return 1;
    }
    if (fn->ncoldsites > 0) {
	for (i = 0; i < fn->nref_globals; i++) {
	    if (strlen(fn->ref_globals[i]) == nlen &&
		memcmp(fn->ref_globals[i], name, nlen) == 0)
		return 1;
	}
    }
    if (fn->ncallsites > 0) {
	if (depth >= 4)
	    return 1;
	for (i = 0; i < fn->ncallsites; i++) {
	    const struct fj_callsite *cs = &fn->callsites[i];
	    const struct fj_func *cfn = cs->callee_fn;
	    if (!cfn ||
		cs->resolved_cmd_gen != psh_cmdtab_gen ||
		cs->resolved_eprog_gen != psh_eprog_gen ||
		cfn->slot_gen != cs->callee_slot_gen ||
		cfn->status != FJ_ST_COMPILED ||
		cfn->eprog_gen != psh_eprog_gen)
		return 1;
	    if (fj_fn_writes_global_name_r(cfn, name, nlen, depth + 1))
		return 1;
	}
    }
    return 0;
}

static int
fj_fn_writes_global_name(const struct fj_func *fn, const char *name, size_t nlen)
{
    return fj_fn_writes_global_name_r(fn, name, nlen, 0);
}

static int
fj_gpm_unwritten_during_fn(const struct fj_func *fn, int gpm_idx)
{
    const char *name = fn->gpm_meta[gpm_idx].name;
    size_t nlen = fn->gpm_meta[gpm_idx].nlen;
    int i;
    if (fn->gpm_meta[gpm_idx].is_written ||
	fn->ncoldsites > 0 || fn->reads_unknown_globals)
	return 0;
    for (i = 0; i < fn->ncallsites; i++) {
	const struct fj_callsite *cs = &fn->callsites[i];
	const struct fj_func *cfn = cs->callee_fn;
	if (!cfn ||
	    cs->resolved_cmd_gen != psh_cmdtab_gen ||
	    cs->resolved_eprog_gen != psh_eprog_gen ||
	    cfn->slot_gen != cs->callee_slot_gen ||
	    cfn->status != FJ_ST_COMPILED ||
	    cfn->eprog_gen != psh_eprog_gen)
	    return 0;
	if (fj_fn_writes_global_name(cfn, name, nlen))
	    return 0;
    }
    return 1;
}

static void
fj_rt_for_init(struct fj_frame *fr, int it_slot, int kind, int src_slot)
{
    struct fj_for_iter *it = &fr->iters_buf[it_slot];
    int i;
    if (it->garr_snap) {
	for (i = 0; i < (int)it->garr_len; i++) fj_free(it->garr_snap[i]);
	fj_free(it->garr_snap);
	it->garr_snap = NULL;
    }
    it->garr_borrowed = NULL;
    for (i = 0; i < it->nvals; i++)
	fj_str_free(&it->vals[i]);
    it->nvals = 0;
    it->kind = kind;
    it->idx = 0;
    it->src_slot = src_slot;

    if (kind == 0) {
	/* "$@" */
	it->count = (size_t)fr->argc;
    } else if (kind == 1) {
	/* local array "${arr[@]}" */
	it->count = fr->arrs[src_slot].len;
    } else if (kind == 2) {
	/* global array "${arr[@]}" - borrow directly when provably unwritten,
	 * otherwise snapshot elements safely. */
	Param pm = fr->gpms[src_slot];
	char **arr = (pm && !(pm->node.flags & (PM_UNSET | PM_AUTOLOAD)) &&
		      PM_TYPE(pm->node.flags) == PM_ARRAY)
	    ? getarrayreadonly(pm) : NULL;
	size_t n = arr ? (size_t)arrlen(arr) : 0;
	it->garr_len = n;
	it->count = n;
	if (n > 0) {
	    if (fj_gpm_unwritten_during_fn(fr->fn, src_slot)) {
		it->garr_borrowed = arr;
	    } else {
		it->garr_snap = (char **)fj_malloc(n * sizeof(char *));
		for (i = 0; i < (int)n; i++) {
		    const char *s = arr[i] ? arr[i] : "";
		    size_t sl = strlen(s);
		    char *cp = (char *)fj_malloc(sl + 1);
		    if (sl) memcpy(cp, s, sl);
		    cp[sl] = '\0';
		    it->garr_snap[i] = cp;
		}
	    }
	}
    } else if (kind == 3) {
	/* static list of evaluated svals (for next in $((idx-1)) ...) */
	const struct fj_forlist *fl = &fr->fn->forlists[src_slot];
	it->nvals = fl->nitems;
	it->count = (size_t)fl->nitems;
	for (i = 0; i < fl->nitems; i++) {
	    fj_str_init(&it->vals[i]);
	    fj_eval_sval_into(fr, fl->items[i], &it->vals[i], 0);
	}
    }
}

static void
fj_for_bind_one(struct fj_frame *fr, int spec,
		const char *p, size_t len, unsigned char asc, int can_borrow)
{
    int vkind = (spec >> 8) & 0x7;
    int vslot = spec & 0xff;
    if (vkind == 0) {
	/* LK_INT */
	mnumber mn;
	if (!len) {
	    fr->ints[vslot] = 0;
	} else if (p[len] == '\0' && psh_parse_math_elem_num(p, &mn)) {
	    fr->ints[vslot] = (mn.type & MN_FLOAT) ? (zlong)mn.u.d : mn.u.l;
	} else {
	    mn = fj_rt_matheval_scoped(fr, p, len);
	    fr->ints[vslot] = (mn.type & MN_FLOAT) ? (zlong)mn.u.d : mn.u.l;
	}
    } else if (vkind == 1) {
	/* LK_FLT */
	mnumber mn;
	if (!len) {
	    fr->flts[vslot] = 0.0;
	} else if (p[len] == '\0' && psh_parse_math_elem_num(p, &mn)) {
	    fr->flts[vslot] = (mn.type & MN_FLOAT) ? mn.u.d : (double)mn.u.l;
	} else {
	    mn = fj_rt_matheval_scoped(fr, p, len);
	    fr->flts[vslot] = (mn.type & MN_FLOAT) ? mn.u.d : (double)mn.u.l;
	}
    } else if (vkind == 2) {
	/* LK_STR */
	if (fr->idx_ptr == fr->strs[vslot].ptr)
	    fr->idx_ptr = NULL;
	if (can_borrow && len >= FJ_SSO_CAP)
	    fj_str_set_borrowed(&fr->strs[vslot], p, len, asc);
	else
	    fj_str_set_raw(&fr->strs[vslot], p, len, asc);
    } else {
	/* Global param */
	Param pm = fr->gpms[vslot];
	if (fr->idx_ptr && pm && PM_TYPE(pm->node.flags) == PM_SCALAR &&
	    pm->u.str == fr->idx_ptr)
	    fr->idx_ptr = NULL;
	if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)))
	    pm = fj_ensure_global_param(fr, vslot, PM_SCALAR);
	if (!pm) return;
	if (pm->node.flags & (PM_READONLY | PM_RESTRICTED)) {
	    zerr("read-only variable: %s", pm->node.nam);
	    fr->err_flag = 1;
	    return;
	}
	if (PM_TYPE(pm->node.flags) == PM_INTEGER ||
	    PM_TYPE(pm->node.flags) == PM_FFLOAT ||
	    PM_TYPE(pm->node.flags) == PM_EFLOAT) {
	    mnumber mn;
	    if (!len) {
		mn.type = MN_INTEGER;
		mn.u.l = 0;
	    } else if (!(p[len] == '\0' && psh_parse_math_elem_num(p, &mn))) {
		mn = fj_rt_matheval_scoped(fr, p, len);
	    }
	    fj_rt_gpm_write_num(fr, vslot, &mn);
	} else if (PM_TYPE(pm->node.flags) == PM_SCALAR) {
	    if (!psh_pm_scalar_set(pm, p, len, asc)) {
		char *ns = (char *)zalloc(len + 1);
		if (len) memcpy(ns, p, len);
		ns[len] = '\0';
		pm->gsu.s->setfn(pm, ns);
	    }
	}
    }
}

static int
fj_rt_for_next(struct fj_frame *fr, int it_slot, int spec1, int spec2)
{
    struct fj_for_iter *it = &fr->iters_buf[it_slot];
    int step = (spec2 >= 0) ? 2 : 1;
    int k;
    if (it->idx >= it->count)
	return 0; /* done */
    for (k = 0; k < step; k++) {
	int sp = (k == 0) ? spec1 : spec2;
	const char *p = "";
	size_t len = 0;
	unsigned char asc = 1;
	int can_borrow = 0;
	size_t cur = it->idx + (size_t)k;
	if (cur < it->count) {
	    if (it->kind == 0) {
		p = fr->argv_ptr[fr->arg_off + cur];
		len = fr->argv_len[fr->arg_off + cur];
		asc = fr->argv_asc[fr->arg_off + cur];
		can_borrow = 1;
	    } else if (it->kind == 1) {
		fj_arr_get_view(&fr->arrs[it->src_slot], (zlong)(cur + 1),
				&p, &len, &asc);
	    } else if (it->kind == 2) {
		char **gsrc = it->garr_borrowed ? it->garr_borrowed : it->garr_snap;
		p = gsrc[cur] ? gsrc[cur] : "";
		len = strlen(p);
		asc = 0;
		can_borrow = (it->garr_borrowed != NULL);
	    } else {
		p = it->vals[cur].ptr;
		len = it->vals[cur].len;
		asc = it->vals[cur].ascii;
	    }
	}
	fj_for_bind_one(fr, sp, p, len, asc, can_borrow);
    }
    it->idx += (size_t)step;
    return 1;
}

/* =========================================================================
 * Direct JIT-to-JIT Call Bridge & Sound Cold-Branch Interpreter Bridge
 * ========================================================================= */

static int fj_exec_compiled(struct fj_func *fn,
			    const char **argv_ptr, size_t *argv_len,
			    unsigned char *argv_asc, int argc,
			    int *ret_out);
static struct fj_func *fj_get_or_compile(Shfunc shf);
static int fj_check_callee_sound(const struct fj_func *caller, Shfunc callee_shf,
				 struct fj_func *callee_fn, uint64_t esc_mask[2]);

static int
fj_env_eligible(void)
{
    int i;
    if (wrappers || psh_any_traced_funcs ||
	sigtrapped[SIGDEBUG] || sigtrapped[SIGZERR] || intrap ||
	incompfunc || errflag || breaks || retflag)
	return 0;
    if (paramtab != realparamtab || paramtab->getnode != psh_std_getparamnode)
	return 0;
    if (SHELL_EMULATION() != EMULATE_ZSH)
	return 0;
    if (!isset(EXECOPT) || isset(XTRACE) || isset(VERBOSE) ||
	isset(ERREXIT) || isset(ERRRETURN) || isset(WARNCREATEGLOBAL) ||
	isset(WARNNESTEDVAR) || isset(KSHARRAYS) || isset(OCTALZEROES) ||
	isset(FORCEFLOAT) || isset(ALLEXPORT) || isset(AUTONAMEDIRS) ||
	isset(SHWORDSPLIT) || isset(GLOBSUBST) || !isset(UNSET) ||
	!isset(CASEMATCH) || isset(PRINTEXITVALUE) || isset(POSIXBUILTINS) ||
	isset(KSHZEROSUBSCRIPT) || isset(KSHGLOB) || isset(SHGLOB) ||
	isset(MAGICEQUALSUBST) || isset(KSHTYPESET))
	return 0;
    for (i = 0; i < ZPC_COUNT; i++) {
	if (zpc_disables[i])
	    return 0;
    }
    return 1;
}

static int
fj_shfunc_eligible(Shfunc shf)
{
    if (!shf || shf->redir || shf->sticky)
	return 0;
    if (shf->node.flags & (PM_UNDEFINED | PM_TAGGED | PM_TAGGED_LOCAL |
			   PM_WARNNESTED))
	return 0;
    if (!shf->funcdef || !shf->funcdef->prog ||
	(shf->funcdef->flags & EF_HEAP))
	return 0;
    if (shf->node.nam && shf->node.nam[0] == 'T' &&
	strcmp(shf->node.nam, "TRAPEXIT") == 0)
	return 0;
    return 1;
}

static void
fj_materialize_locals(struct fj_frame *fr, int nloc, const uint64_t *mask)
{
    struct fj_func *fn = fr->fn;
    int i;
    if (nloc > fn->nlocals) nloc = fn->nlocals;
    for (i = 0; i < nloc; i++) {
	const struct fj_local_meta *lm = &fn->locals[i];
	int flags = PM_LOCAL;
	Param pm;
	if (mask && !(mask[i >> 6] & (1ULL << (i & 63))))
	    continue;
	if (!(fr->cond_live[i >> 6] & (1ULL << (i & 63))))
	    continue;
	if (lm->kind == LK_INT) flags |= PM_INTEGER;
	else if (lm->kind == LK_FLT) flags |= PM_FFLOAT;
	else if (lm->kind == LK_ARR) flags |= PM_ARRAY;
	else flags |= PM_SCALAR;
	pm = createparam(lm->name, flags);
	if (!pm) continue;
	psh_scope_setlevel(pm, locallevel);
	if (lm->kind == LK_INT) {
	    pm->u.val = fr->ints[lm->slot];
	} else if (lm->kind == LK_FLT) {
	    pm->base = lm->fprec;
	    pm->u.dval = fr->flts[lm->slot];
	} else if (lm->kind == LK_STR) {
	    const struct fj_str *s = &fr->strs[lm->slot];
	    char *ns = (char *)zalloc(s->len + 1);
	    if (s->len) memcpy(ns, s->ptr, s->len);
	    ns[s->len] = '\0';
	    pm->u.str = ns;
	} else if (lm->kind == LK_ARR) {
	    const struct fj_arr *a = &fr->arrs[lm->slot];
	    char **na = (char **)zalloc((a->len + 1) * sizeof(char *));
	    size_t k;
	    for (k = 0; k < a->len; k++) {
		const char *ep;
		size_t el;
		fj_arr_get_view(a, (zlong)(k + 1), &ep, &el, NULL);
		na[k] = (char *)zalloc(el + 1);
		if (el) memcpy(na[k], ep, el);
		na[k][el] = '\0';
	    }
	    na[a->len] = NULL;
	    pm->u.arr = na;
	}
    }
    psh_param_struct_gen++;
}

static void
fj_syncback_locals(struct fj_frame *fr, int nloc, const uint64_t *mask)
{
    struct fj_func *fn = fr->fn;
    int i;
    fr->idx_ptr = NULL;
    if (nloc > fn->nlocals) nloc = fn->nlocals;
    for (i = 0; i < nloc; i++) {
	const struct fj_local_meta *lm = &fn->locals[i];
	Param pm;
	if (mask && !(mask[i >> 6] & (1ULL << (i & 63))))
	    continue;
	if (!(fr->cond_live[i >> 6] & (1ULL << (i & 63))))
	    continue;
	pm = (Param)gethashnode2(paramtab, lm->name);
	if (!pm || pm->level != locallevel)
	    continue;
	if (pm->node.flags & PM_UNSET) {
	    if (lm->kind == LK_INT) fr->ints[lm->slot] = 0;
	    else if (lm->kind == LK_FLT) fr->flts[lm->slot] = 0.0;
	    else if (lm->kind == LK_STR) fj_str_set_raw(&fr->strs[lm->slot], "", 0, 1);
	    else if (lm->kind == LK_ARR) fj_arr_clear(&fr->arrs[lm->slot]);
	    continue;
	}
	if (lm->kind == LK_INT && PM_TYPE(pm->node.flags) == PM_INTEGER) {
	    fr->ints[lm->slot] = pm->gsu.i->getfn(pm);
	} else if (lm->kind == LK_FLT &&
		   (PM_TYPE(pm->node.flags) == PM_FFLOAT ||
		    PM_TYPE(pm->node.flags) == PM_EFLOAT)) {
	    fr->flts[lm->slot] = pm->gsu.f->getfn(pm);
	} else if (lm->kind == LK_STR && PM_TYPE(pm->node.flags) == PM_SCALAR) {
	    const char *s = pm->gsu.s->getfn(pm);
	    if (s) {
		size_t sl = strlen(s);
		fj_str_set_raw(&fr->strs[lm->slot], s, sl,
			       fj_check_plain_ascii(s, sl));
	    } else {
		fj_str_set_raw(&fr->strs[lm->slot], "", 0, 1);
	    }
	} else if (lm->kind == LK_ARR && PM_TYPE(pm->node.flags) == PM_ARRAY) {
	    char **arr = getarrayreadonly(pm);
	    fj_arr_clear(&fr->arrs[lm->slot]);
	    if (arr) {
		size_t k;
		for (k = 0; arr[k]; k++) {
		    size_t el = strlen(arr[k]);
		    fj_arr_push_raw(&fr->arrs[lm->slot], arr[k], el,
				    fj_check_plain_ascii(arr[k], el));
		}
	    }
	}
    }
}

static int
fj_sval_borrowed_gpm(const struct fj_sval *svals, int sv_idx)
{
    const struct fj_sval *sv = &svals[sv_idx];
    switch (sv->kind) {
    case SV_GVAR:
    case SV_GARR_ELEM:
    case SV_ASSOC_GET_I2:
	return sv->a;
    case SV_ARG_DEF:
	return fj_sval_borrowed_gpm(svals, sv->b);
    case SV_VAR_DEF: {
	int a = fj_sval_borrowed_gpm(svals, sv->a);
	int b = fj_sval_borrowed_gpm(svals, sv->b);
	if (a == -2 || b == -2) return -2;
	if (a >= 0 && b >= 0 && a != b) return -2;
	return (a >= 0) ? a : b;
    }
    case SV_TRIM_LSPACE:
    case SV_TRIM_RSPACE:
	return fj_sval_borrowed_gpm(svals, sv->a);
    default:
	return -1;
    }
}

static void
fj_rt_call_direct(struct fj_frame *fr, int cs_idx)
{
    struct fj_func *fn = fr->fn;
    struct fj_callsite *cs = &fn->callsites[cs_idx];
    const char *aptrs[FJ_MAX_CALL_ARGS];
    size_t alens[FJ_MAX_CALL_ARGS];
    unsigned char aasc[FJ_MAX_CALL_ARGS];
    struct fj_str abufs[FJ_MAX_CALL_ARGS];
    int i, ret = 0;

    /* Evaluate arguments first */
    for (i = 0; i < cs->nargs; i++) {
	fj_str_init(&abufs[i]);
	fj_eval_sval_view(fr, cs->arg_svals[i], &abufs[i],
			  &aptrs[i], &alens[i], &aasc[i]);
    }

    /* Resolve or validate callee */
    if (cs->resolved_cmd_gen != psh_cmdtab_gen ||
	cs->resolved_eprog_gen != psh_eprog_gen) {
	HashNode hn = shfunctab->getnode(shfunctab, cs->name);
	cs->shf = NULL;
	cs->callee_fn = NULL;
	cs->callee_slot_gen = 0;
	cs->esc_mask[0] = 0;
	cs->esc_mask[1] = 0;
	cs->sound_direct = -1;
	if (hn && !(hn->flags & DISABLED)) {
	    Shfunc cshf = (Shfunc)hn;
	    cs->shf = cshf;
	    if (fj_shfunc_eligible(cshf)) {
		struct fj_func *cfn = fj_get_or_compile(cshf);
		if (cfn && cfn->status == FJ_ST_COMPILED) {
		    cs->callee_fn = cfn;
		    cs->callee_slot_gen = cfn->slot_gen;
		}
		if (fj_check_callee_sound(fn, cshf, cs->callee_fn, cs->esc_mask)) {
		    cs->sound_direct = cs->callee_fn ? 1 : 2;
		} else {
		    cs->sound_direct = -1;
		}
	    } else {
		/* Non-eligible shfunc (e.g. sticky/traced/redir): materialize all live locals */
		cs->esc_mask[0] = ~0ULL;
		cs->esc_mask[1] = ~0ULL;
	    }
	}
	cs->resolved_cmd_gen = psh_cmdtab_gen;
	cs->resolved_eprog_gen = psh_eprog_gen;
    }

    /* Detect cache-slot eviction before dispatching through cached callee_fn */
    if (cs->callee_fn &&
	(cs->callee_fn->slot_gen != cs->callee_slot_gen ||
	 cs->callee_fn->eprog_gen != psh_eprog_gen ||
	 cs->callee_fn->status != FJ_ST_COMPILED)) {
	cs->callee_fn = NULL;
	cs->callee_slot_gen = 0;
    }

    /* Fast direct JIT-to-JIT dispatch (both disjoint AND selective dynamic-scope!) */
    if (cs->callee_fn &&
	cs->callee_fn->slot_gen == cs->callee_slot_gen &&
	cs->callee_fn->status == FJ_ST_COMPILED &&
	cs->callee_fn->eprog_gen == psh_eprog_gen &&
	fj_depth < FJ_MAX_DEPTH && fj_env_eligible()) {
	int need_scope = (cs->sound_direct <= 0 && cs->nlocals_live > 0 &&
			  (cs->esc_mask[0] | cs->esc_mask[1]) != 0);
	int saved_mb = opts[MULTIBYTE];
	int saved_eg = opts[EXTENDEDGLOB];
	int changed_mb = ((fr->nomultibyte ? 0 : 1) != saved_mb);
	int changed_eg = (fn->opt_extendedglob && !saved_eg);
	int ok;
	cs->callee_fn->last_used = ++fj_lru_clock;
	/* Protect borrowed global arguments against callee mutation (UAF).
	 * Short strings (<64B) use inline stack storage; large strings skip
	 * copying when the leaf callee provably never writes that global. */
	for (i = 0; i < cs->nargs; i++) {
	    int bg;
	    if (alens[i] == 0 || aptrs[i] == abufs[i].ptr)
		continue;
	    bg = fj_sval_borrowed_gpm(fn->svals, cs->arg_svals[i]);
	    if (bg == -2 ||
		(bg >= 0 &&
		 (alens[i] < FJ_SSO_CAP ||
		  fj_fn_writes_global_name(cs->callee_fn,
					   fn->gpm_meta[bg].name,
					   fn->gpm_meta[bg].nlen)))) {
		fj_str_set_raw(&abufs[i], aptrs[i], alens[i], aasc[i]);
		aptrs[i] = abufs[i].ptr;
	    }
	}
	if (fn->ngavs) fj_flush_gavs(fr);
	if (changed_mb) {
	    opts[MULTIBYTE] = fr->nomultibyte ? 0 : 1;
	    psh_inittyptab_multibyte_only();
	}
	if (changed_eg)
	    opts[EXTENDEDGLOB] = 1;
	if (need_scope) {
	    queue_signals();
	    startparamscope();
	    fj_materialize_locals(fr, cs->nlocals_live, cs->esc_mask);
	    unqueue_signals();
	}
	ok = fj_exec_compiled(cs->callee_fn, aptrs, alens, aasc, cs->nargs, &ret);
	if (need_scope) {
	    queue_signals();
	    if (!errflag)
		fj_syncback_locals(fr, cs->nlocals_live, cs->esc_mask);
	    endparamscope();
	    psh_param_struct_gen++;
	    unqueue_signals();
	    fn->gpm_struct_gen = 0;
	}
	if (changed_eg)
	    opts[EXTENDEDGLOB] = saved_eg;
	if (changed_mb) {
	    opts[MULTIBYTE] = saved_mb;
	    psh_inittyptab_multibyte_only();
	}
	if (ok) {
	    fr->lastval = ret;
	    if (errflag || exit_pending) fr->err_flag = 1;
	    fj_refresh_gpms(fr);
	    if (fn->ngavs) fj_refresh_gavs(fr);
	    goto cleanup;
	}
    }

    /* Non-JIT fallback via doshfunc (including selective dynamic-scope materialization!) */
    if (cs->shf) {
	LinkList llist;
	union linkroot sroot;
	struct linknode snodes[FJ_MAX_CALL_ARGS + 1];
	int q, need_scope = (cs->sound_direct <= 0 && cs->nlocals_live > 0 &&
			     (cs->esc_mask[0] | cs->esc_mask[1]) != 0);
	int saved_mb = opts[MULTIBYTE];
	int saved_eg = opts[EXTENDEDGLOB];
	int changed_mb = ((fr->nomultibyte ? 0 : 1) != saved_mb);
	int changed_eg = (fn->opt_extendedglob && !saved_eg);

	if (fn->ngavs) fj_flush_gavs(fr);
	pushheap();
	sroot.list.first = NULL;
	sroot.list.last = &sroot.node;
	sroot.list.flags = 0;
	llist = &sroot;
	/* Node 0 = function name */
	snodes[0].dat = dupstring(cs->name);
	snodes[0].prev = &sroot.node;
	snodes[0].next = NULL;
	sroot.list.first = &snodes[0];
	sroot.list.last = &snodes[0];
	for (i = 0; i < cs->nargs; i++) {
	    snodes[i + 1].dat = dupstrpfx(aptrs[i], alens[i]);
	    snodes[i + 1].prev = sroot.list.last;
	    snodes[i + 1].next = NULL;
	    sroot.list.last->next = &snodes[i + 1];
	    sroot.list.last = &snodes[i + 1];
	}
	if (changed_mb) {
	    opts[MULTIBYTE] = fr->nomultibyte ? 0 : 1;
	    psh_inittyptab_multibyte_only();
	}
	if (changed_eg)
	    opts[EXTENDEDGLOB] = 1;
	if (need_scope) {
	    queue_signals();
	    startparamscope();
	    fj_materialize_locals(fr, cs->nlocals_live, cs->esc_mask);
	    unqueue_signals();
	}
	{
	    unsigned char *ocs = cmdstack;
	    int ocsp = cmdsp, osfc = sfcontext;
	    if (nsigtrapped) {
		struct fj_frame *ap;
		for (ap = fj_active_frame; ap; ap = ap->prev_frame) {
		    fj_materialize_borrowed_strs(ap);
		    fj_snapshot_frame_args(ap);
		    fj_snapshot_frame_iters(ap);
		    ap->idx_ptr = NULL;
		}
	    }
	    cmdstack = alloc_cmdstack();
	    cmdsp = 0;
	    if (sfcontext == SFC_NONE)
		sfcontext = SFC_DIRECT;
	    q = queue_signal_level();
	    dont_queue_signals();
	    doshfunc(cs->shf, llist, 0);
	    restore_queue_signals(q);
	    sfcontext = osfc;
	    free_cmdstack(cmdstack);
	    cmdstack = ocs;
	    cmdsp = ocsp;
	}
	if (need_scope) {
	    queue_signals();
	    if (!errflag)
		fj_syncback_locals(fr, cs->nlocals_live, cs->esc_mask);
	    endparamscope();
	    psh_param_struct_gen++;
	    unqueue_signals();
	    fn->gpm_struct_gen = 0;
	}
	if (changed_eg)
	    opts[EXTENDEDGLOB] = saved_eg;
	if (changed_mb) {
	    opts[MULTIBYTE] = saved_mb;
	    psh_inittyptab_multibyte_only();
	}
	fr->lastval = lastval;
	if (errflag) fr->err_flag = 1;
	popheap();

	/* Check if callee just compiled on call #2 so next call is direct JIT! */
	if (!cs->callee_fn && fj_shfunc_eligible(cs->shf)) {
	    struct fj_func *cfn = fj_get_or_compile(cs->shf);
	    if (cfn && cfn->status == FJ_ST_COMPILED) {
		cs->callee_fn = cfn;
		cs->callee_slot_gen = cfn->slot_gen;
		cs->esc_mask[0] = 0;
		cs->esc_mask[1] = 0;
		if (fj_check_callee_sound(fn, cs->shf, cfn, cs->esc_mask))
		    cs->sound_direct = 1;
		else
		    cs->sound_direct = -1;
	    }
	}
	fj_refresh_gpms(fr);
	if (fn->ngavs) fj_refresh_gavs(fr);
	goto cleanup;
    }

    /* Last resort: command disappeared -> report error */
    zerr("command not found: %s", cs->name);
    fr->lastval = 127;
    fr->err_flag = 1;

cleanup:
    for (i = 0; i < cs->nargs; i++)
	fj_str_free(&abufs[i]);
}

static void
fj_rt_exec_cold(struct fj_frame *fr, int cold_idx)
{
    struct fj_func *fn = fr->fn;
    const struct fj_coldsite *cs = &fn->coldsites[cold_idx];
    unsigned char saved_opts[OPT_SIZE];
    char **saved_pparams = pparams;
    char *saved_scriptname = scriptname;
    int saved_loops = loops;
    int saved_noerrexit = noerrexit;
    int saved_thisjob = thisjob;
    int saved_breaks = breaks;
    int saved_contflag = contflag;
    int saved_retflag = retflag;
    int saved_mb = opts[MULTIBYTE];
    struct funcstack fstack;
    struct estate est;
    char **new_pp;
    int i, old_ll;
    wordcode *tmp_prog = NULL;
    struct eprog tmp_ep;

    if (fn->ngavs)
	fj_flush_gavs(fr);

    queue_signals();
    pushheap();
    memcpy(saved_opts, opts, OPT_SIZE);

    if (fn->opt_emulate_zsh) {
	installemulation(EMULATE_ZSH, opts);
	opts[LOCALOPTIONS] = 1;
    }
    opts[MULTIBYTE] = fr->nomultibyte ? 0 : 1;
    if (fn->opt_extendedglob) opts[EXTENDEDGLOB] = 1;
    if (fn->opt_noerrexit) opts[ERREXIT] = 0;
    if (opts[MULTIBYTE] != saved_mb)
	psh_inittyptab_multibyte_only();

    /* Build temporary pparams */
    new_pp = (char **)zalloc((size_t)(fr->argc + 1) * sizeof(char *));
    for (i = 0; i < fr->argc; i++) {
	size_t l = fr->argv_len[fr->arg_off + i];
	new_pp[i] = (char *)zalloc(l + 1);
	if (l) memcpy(new_pp[i], fr->argv_ptr[fr->arg_off + i], l);
	new_pp[i][l] = '\0';
    }
    new_pp[fr->argc] = NULL;
    pparams = new_pp;

    /* Push funcstack & paramscope, materialize all unboxed locals */
    fstack.name = fn->fname ? fn->fname : "";
    fstack.caller = funcstack ? funcstack->name : (scriptname ? scriptname : "zsh");
    fstack.filename = fn->shf ? fn->shf->filename : NULL;
    fstack.lineno = 0;
    fstack.flineno = fn->shf ? fn->shf->lineno : 0;
    fstack.tp = FS_FUNC;
    fstack.prev = funcstack;
    funcstack = &fstack;
    scriptname = fstack.name;

    old_ll = locallevel;
    startparamscope();
    fj_materialize_locals(fr, cs->nlocals_live, NULL);

    loops = cs->loop_depth;
    breaks = 0;
    contflag = 0;
    retflag = 0;
    lastval = fr->lastval;
    thisjob = -1;

    if (cs->is_tail || !cs->stop_pc) {
	est.prog = fn->eprog;
	est.pc = cs->start_pc;
	est.strs = fn->eprog->strs;
    } else {
	size_t nwords = (size_t)(cs->stop_pc - cs->start_pc);
	Wordcode scan, last_list = NULL;
	tmp_prog = (wordcode *)malloc((nwords + 2) * sizeof(wordcode));
	memcpy(tmp_prog, cs->start_pc, nwords * sizeof(wordcode));
	tmp_prog[nwords] = WCB_END();
	/* Mark Z_END on the final top-level WC_LIST in the slice */
	scan = tmp_prog;
	while (scan < tmp_prog + nwords && wc_code(*scan) == WC_LIST) {
	    wordcode lc = *scan;
	    last_list = scan;
	    if (WC_LIST_TYPE(lc) & Z_SIMPLE) {
		scan += 1 + WC_LIST_SKIP(lc);
	    } else {
		Wordcode sp = scan + 1;
		while (sp < tmp_prog + nwords && wc_code(*sp) == WC_SUBLIST) {
		    wordcode sc = *sp++;
		    sp += WC_SUBLIST_SKIP(sc);
		    if (WC_SUBLIST_TYPE(sc) == WC_SUBLIST_END)
			break;
		}
		scan = sp;
	    }
	}
	if (last_list)
	    *last_list |= wc_bdata(Z_END);
	tmp_ep = *fn->eprog;
	tmp_ep.prog = tmp_prog;
	tmp_ep.flags = (tmp_ep.flags & ~EF_REAL) | EF_HEAP;
	tmp_ep.nref = -1;
	est.prog = &tmp_ep;
	est.pc = tmp_prog;
	est.strs = tmp_ep.strs;
    }

    {
	int q = queue_signal_level();
	if (nsigtrapped) {
	    struct fj_frame *ap;
	    for (ap = fj_active_frame; ap; ap = ap->prev_frame) {
		if (!cs->is_func_tail || ap != fr) {
		    fj_materialize_borrowed_strs(ap);
		    fj_snapshot_frame_args(ap);
		    fj_snapshot_frame_iters(ap);
		}
		ap->idx_ptr = NULL;
	    }
	}
	dont_queue_signals();
	execlist(&est, 1, 0);
	restore_queue_signals(q);
    }

    if (tmp_prog)
	free(tmp_prog);

    /* Capture execution state & modified locals back into frame */
    fr->lastval = lastval;
    fr->nomultibyte = !opts[MULTIBYTE];
    if (errflag)
	fr->err_flag = 1;
    if (retflag) {
	fr->ret_flag = 1;
	fr->ret_val = lastval;
    }
    if (breaks) {
	fr->break_cnt = breaks;
	fr->cont_flag = contflag;
    }

    /* Sync modified locals back unless cold block returned/errored or is function tail. */
    if (!cs->is_func_tail && !fr->ret_flag && !fr->err_flag)
	fj_syncback_locals(fr, cs->nlocals_live, NULL);

    endparamscope();
    psh_param_struct_gen++;
    (void)old_ll;
    funcstack = fstack.prev;
    scriptname = saved_scriptname;
    loops = saved_loops;
    noerrexit = saved_noerrexit;
    thisjob = saved_thisjob;
    breaks = saved_breaks;
    contflag = saved_contflag;
    retflag = saved_retflag;

    freearray(pparams);
    pparams = saved_pparams;

    {
	int cur_mb = opts[MULTIBYTE];
	memcpy(opts, saved_opts, OPT_SIZE);
	if (opts[MULTIBYTE] != cur_mb)
	    psh_inittyptab_multibyte_only();
    }

    popheap();
    unqueue_signals();

    fn->gpm_struct_gen = 0;
    if (!cs->is_func_tail) {
	fj_refresh_gpms(fr);
	if (fn->ngavs)
	    fj_refresh_gavs(fr);
    }
}

/* =========================================================================
 * Function Cache & Pool Management
 * ========================================================================= */

static void
fj_func_free_pools(struct fj_func *fn)
{
    int i;
    queue_signals();
    free(fn->fname);
    for (i = 0; i < fn->nlocals; i++) free(fn->locals[i].name);
    free(fn->locals);
    for (i = 0; i < fn->ngpms; i++) free(fn->gpm_meta[i].name);
    free(fn->gpm_meta);
    for (i = 0; i < fn->nref_globals; i++) free(fn->ref_globals[i]);
    free(fn->ref_globals);
    for (i = 0; i < fn->nlits; i++) free(fn->lit_strs[i]);
    free(fn->lit_strs);
    free(fn->lit_lens);
    free(fn->lit_asc);
    free(fn->svals);
    free(fn->bmaps);
    free(fn->tmpls);
    free(fn->forlists);
    for (i = 0; i < fn->ncallsites; i++) free(fn->callsites[i].name);
    free(fn->callsites);
    free(fn->coldsites);
    for (i = 0; i < fn->nmfuncs; i++) free(fn->mfunc_names[i]);
    free(fn->mfunc_names);
    free(fn->mfuncs);
    memset(fn, 0, sizeof(*fn));
    unqueue_signals();
}

static struct fj_func *
fj_cache_lookup(Wordcode prog_key, int create)
{
    unsigned idx = (unsigned)(((uintptr_t)prog_key >> 4) & (FJ_CACHE_SIZE - 1));
    unsigned probe;
    struct fj_func *victim = NULL;

    for (probe = 0; probe < 16; probe++) {
	struct fj_func *e = &fj_cache[(idx + probe) & (FJ_CACHE_SIZE - 1)];
	if (e->status != FJ_ST_EMPTY && e->prog_key == prog_key) {
	    if (e->eprog_gen == psh_eprog_gen) {
		e->last_used = ++fj_lru_clock;
		return e;
	    }
	    /* Stale eprog generation: never reset a frame still executing on stack */
	    if (e->active_count > 0)
		return NULL;
	    fj_func_free_pools(e);
	    if (!create) return NULL;
	    e->prog_key = prog_key;
	    e->eprog_gen = psh_eprog_gen;
	    e->slot_gen = ++fj_slot_gen_seq;
	    e->status = FJ_ST_WARMING;
	    e->last_used = ++fj_lru_clock;
	    return e;
	}
	if (e->status == FJ_ST_EMPTY) {
	    if (!create) return NULL;
	    e->prog_key = prog_key;
	    e->eprog_gen = psh_eprog_gen;
	    e->slot_gen = ++fj_slot_gen_seq;
	    e->status = FJ_ST_WARMING;
	    e->last_used = ++fj_lru_clock;
	    return e;
	}
	if (e->status != FJ_ST_COMPILING && e->active_count == 0 &&
	    (!victim || e->last_used < victim->last_used))
	    victim = e;
    }
    if (!create || !victim) return NULL;
    fj_func_free_pools(victim);
    victim->prog_key = prog_key;
    victim->eprog_gen = psh_eprog_gen;
    victim->slot_gen = ++fj_slot_gen_seq;
    victim->status = FJ_ST_WARMING;
    victim->last_used = ++fj_lru_clock;
    return victim;
}

/* =========================================================================
 * Wordcode String Reader & Escape / Reference Scanner
 * ========================================================================= */

static inline const char *
fj_wc_rawstr(Eprog prog, wordcode wc, char shortbuf[4], int *htok_out)
{
    if (htok_out) *htok_out = (int)(wc & 1);
    if (wc == 6 || wc == 7)
	return "";
    if (wc & 2) {
	shortbuf[0] = (char)((wc >> 3) & 0xff);
	shortbuf[1] = (char)((wc >> 11) & 0xff);
	shortbuf[2] = (char)((wc >> 19) & 0xff);
	shortbuf[3] = '\0';
	return shortbuf;
    }
    return prog->strs + (wc >> 2);
}

static inline int
fj_is_ident_start(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static inline int
fj_is_ident_char(unsigned char c)
{
    return fj_is_ident_start(c) || (c >= '0' && c <= '9');
}

/* Collect all identifiers referenced in a string (conservatively) */
static void
fj_scan_str_idents(const char *s,
		   char ***names_p, int *nnames_p, int *cap_p,
		   uint8_t *unknown_p)
{
    const char *p = s;
    while (*p) {
	unsigned char c = (unsigned char)*p;
	if (c == (unsigned char)Meta && p[1]) {
	    p += 2;
	    continue;
	}
	/* Indirect parameter expansion (P) or eval-like flags -> conservative unknown */
	if ((c == (unsigned char)String || c == (unsigned char)Qstring) &&
	    p[1] == Inbrace && (p[2] == Inpar || p[2] == '(')) {
	    const char *q = p + 3;
	    while (*q && *q != Outpar && *q != ')') {
		if (*q == 'P') { *unknown_p = 1; return; }
		q++;
	    }
	}
	if (fj_is_ident_start(c)) {
	    const char *st = p;
	    size_t len;
	    int i, found = 0;
	    p++;
	    while (fj_is_ident_char((unsigned char)*p)) p++;
	    len = (size_t)(p - st);
	    for (i = 0; i < *nnames_p; i++) {
		if (strlen((*names_p)[i]) == len &&
		    memcmp((*names_p)[i], st, len) == 0) {
		    found = 1;
		    break;
		}
	    }
	    if (!found && *nnames_p < 512) {
		if (*nnames_p >= *cap_p) {
		    *cap_p = *cap_p ? (*cap_p * 2) : 32;
		    *names_p = (char **)realloc(*names_p, (size_t)(*cap_p) * sizeof(char *));
		}
		(*names_p)[*nnames_p] = (char *)malloc(len + 1);
		memcpy((*names_p)[*nnames_p], st, len);
		(*names_p)[*nnames_p][len] = '\0';
		(*nnames_p)++;
	    }
	    continue;
	}
	p++;
    }
}

static int fj_eprog_disjoint_from_locals_r(const struct fj_func *caller,
					   Shfunc callee_shf,
					   Shfunc *visited, int *nvisited_p,
					   uint64_t esc_mask[2]);

struct fj_comp;
struct fj_inprog {
    Shfunc shf;
    struct fj_comp *comp;
};
static struct fj_inprog fj_inprog_stack[8];
static int fj_inprog_depth = 0;

static void fj_compile_shfunc(Shfunc shf, struct fj_func *fn);
static void fj_check_callee_sound_r(const struct fj_func *caller,
				    Shfunc callee_shf,
				    struct fj_func *callee_fn,
				    Shfunc *visited, int *nvisited_p,
				    uint64_t esc_mask[2]);

static int
fj_check_callee_sound(const struct fj_func *caller, Shfunc callee_shf,
		      struct fj_func *callee_fn, uint64_t esc_mask[2])
{
    Shfunc visited[64];
    int nvisited = 0;
    esc_mask[0] = 0;
    esc_mask[1] = 0;
    fj_check_callee_sound_r(caller, callee_shf, callee_fn, visited, &nvisited, esc_mask);
    return (esc_mask[0] | esc_mask[1]) == 0;
}

/* =========================================================================
 * Compiler State & Pool Builders
 * ========================================================================= */

struct fj_loop_ctx {
    int break_lbl;
    int cont_lbl;
};

struct fj_comp {
    struct fj_func *fn;
    Eprog eprog;
    Wordcode prog_end;
    const char *reject_reason;

    /* IR buffer */
    struct fj_ins *ins;
    int nins;
    int nlabels;

    /* Loops & conditional-branch depth */
    struct fj_loop_ctx loops[16];
    int loop_depth;
    int branch_depth;

    /* Local & global builders (copied to fn on success) */
    struct fj_local_meta locals[FJ_MAX_LOCALS];
    int nlocals;
    struct fj_gpm_meta gpm_meta[FJ_MAX_GPMS];
    int ngpms;
    int gav_gpm_idx[FJ_MAX_GAVS];
    int ngavs;

    char *ref_globals[FJ_MAX_REFNAMES];
    int ref_last_cold_site[FJ_MAX_REFNAMES];
    int nref_globals;

    char *lit_strs[FJ_MAX_LITS];
    size_t lit_lens[FJ_MAX_LITS];
    unsigned char lit_asc[FJ_MAX_LITS];
    int nlits;

    struct fj_sval svals[FJ_MAX_SVALS];
    int nsvals;

    struct fj_bmap bmaps[FJ_MAX_BMAPS];
    int nbmaps;

    struct fj_tmpl tmpls[FJ_MAX_TMPLS];
    int ntmpls;

    struct fj_forlist forlists[16];
    int nforlists;

    struct fj_callsite callsites[FJ_MAX_CALLSITES];
    int ncallsites;

    struct fj_coldsite coldsites[FJ_MAX_COLDSITES];
    int ncoldsites;
    char *cold_decl_names[16];
    int cold_decl_site[16];
    int ncold_decl_names;

    char *mfunc_names[FJ_MAX_MFUNCS];
    int nmfuncs;

    int nints;
    int nflts;
    int nstrs;
    int narrs;
    int ntints;
    int ntflts;
    int ntnums;
    int niters;

    /* Current compile-time nomultibyte option state */
    int cur_nomb;
    int cur_extglob;
    int failed;
    int16_t str_const_lit[FJ_MAX_STRS];
};

static void
fj_check_callee_sound_r(const struct fj_func *caller,
			Shfunc callee_shf,
			struct fj_func *callee_fn,
			Shfunc *visited, int *nvisited_p,
			uint64_t esc_mask[2])
{
    int i, j;
    if (caller->nlocals == 0)
	return;
    if (!callee_shf)
	return;
    for (i = 0; i < *nvisited_p; i++) {
	if (visited[i] == callee_shf)
	    return;
    }
    if (*nvisited_p >= 64) {
	esc_mask[0] = ~0ULL;
	esc_mask[1] = ~0ULL;
	return;
    }
    visited[(*nvisited_p)++] = callee_shf;

    /* 1) Check if callee is currently mid-compilation (mutual recursion!) */
    for (i = 0; i < fj_inprog_depth; i++) {
	if (fj_inprog_stack[i].shf == callee_shf) {
	    struct fj_comp *ic = fj_inprog_stack[i].comp;
	    if (ic->fn->reads_unknown_globals) {
		esc_mask[0] = ~0ULL;
		esc_mask[1] = ~0ULL;
		return;
	    }
	    for (i = 0; i < caller->nlocals; i++) {
		for (j = 0; j < ic->nref_globals; j++) {
		    if (strcmp(caller->locals[i].name, ic->ref_globals[j]) == 0) {
			esc_mask[i >> 6] |= (1ULL << (i & 63));
			break;
		    }
		}
	    }
	    for (j = 0; j < ic->ncallsites; j++) {
		HashNode hn = shfunctab->getnode(shfunctab, ic->callsites[j].name);
		Shfunc gshf;
		struct fj_func *gfn;
		if (!hn || (hn->flags & DISABLED)) {
		    esc_mask[0] = ~0ULL;
		    esc_mask[1] = ~0ULL;
		    return;
		}
		gshf = (Shfunc)hn;
		gfn = (gshf->funcdef && gshf->funcdef->prog)
		    ? fj_cache_lookup(gshf->funcdef->prog, 0) : NULL;
		fj_check_callee_sound_r(caller, gshf, gfn, visited, nvisited_p, esc_mask);
	    }
	    return;
	}
    }

    /* 2) Compiled callee: exact ref_globals + recursive transitive check */
    if (callee_fn && callee_fn->status == FJ_ST_COMPILED) {
	if (callee_fn->reads_unknown_globals) {
	    if (fj_debug())
		fprintf(stderr, "  [fjit-esc] %s -> %s: reads_unknown_globals\n",
			caller->shf ? caller->shf->node.nam : "?", callee_shf->node.nam);
	    esc_mask[0] = ~0ULL;
	    esc_mask[1] = ~0ULL;
	    return;
	}
	for (i = 0; i < caller->nlocals; i++) {
	    for (j = 0; j < callee_fn->nref_globals; j++) {
		if (strcmp(caller->locals[i].name, callee_fn->ref_globals[j]) == 0) {
		    if (fj_debug())
			fprintf(stderr, "  [fjit-esc] %s local '%s' -> compiled %s\n",
				caller->shf ? caller->shf->node.nam : "?",
				caller->locals[i].name, callee_shf->node.nam);
		    esc_mask[i >> 6] |= (1ULL << (i & 63));
		    break;
		}
	    }
	}
	for (j = 0; j < callee_fn->ncallsites; j++) {
	    struct fj_callsite *ccs = &callee_fn->callsites[j];
	    HashNode hn = shfunctab->getnode(shfunctab, ccs->name);
	    Shfunc gshf;
	    struct fj_func *gfn;
	    if (!hn || (hn->flags & DISABLED)) {
		esc_mask[0] = ~0ULL;
		esc_mask[1] = ~0ULL;
		return;
	    }
	    gshf = (Shfunc)hn;
	    gfn = (gshf->funcdef && gshf->funcdef->prog)
		? fj_cache_lookup(gshf->funcdef->prog, 0) : NULL;
	    fj_check_callee_sound_r(caller, gshf, gfn, visited, nvisited_p, esc_mask);
	}
	return;
    }

    /* 4) Non-JIT callee: exact wordcode walker (tracks callee's own locals + callees) */
    (void)fj_eprog_disjoint_from_locals_r(caller, callee_shf, visited, nvisited_p, esc_mask);
}

struct fj_comp_mark {
    int nins;
    int nlocals;
    int nints;
    int nflts;
    int nstrs;
    int narrs;
    int cur_nomb;
    int cur_extglob;
    int16_t str_const_lit[FJ_MAX_STRS];
};

static void
fj_comp_save(const struct fj_comp *c, struct fj_comp_mark *m)
{
    m->nins = c->nins;
    m->nlocals = c->nlocals;
    m->nints = c->nints;
    m->nflts = c->nflts;
    m->nstrs = c->nstrs;
    m->narrs = c->narrs;
    m->cur_nomb = c->cur_nomb;
    m->cur_extglob = c->cur_extglob;
    memcpy(m->str_const_lit, c->str_const_lit, sizeof(m->str_const_lit));
}

static void
fj_comp_restore(struct fj_comp *c, const struct fj_comp_mark *m)
{
    int i;
    for (i = m->nlocals; i < c->nlocals; i++) {
	free(c->locals[i].name);
	c->locals[i].name = NULL;
    }
    c->nins = m->nins;
    c->nlocals = m->nlocals;
    c->nints = m->nints;
    c->nflts = m->nflts;
    c->nstrs = m->nstrs;
    c->narrs = m->narrs;
    c->cur_nomb = m->cur_nomb;
    c->cur_extglob = m->cur_extglob;
    memcpy(c->str_const_lit, m->str_const_lit, sizeof(c->str_const_lit));
}

static void
fj_fail(struct fj_comp *c, const char *reason)
{
    if (!c->failed) {
	c->failed = 1;
	c->reject_reason = reason;
    }
}

static int
fj_new_lbl(struct fj_comp *c)
{
    if (c->nlabels >= FJ_MAX_LABELS) { fj_fail(c, "too many labels"); return 0; }
    return c->nlabels++;
}

static int
fj_emit(struct fj_comp *c, uint8_t op, uint8_t flags, int16_t a, int32_t b, int64_t imm)
{
    if (c->failed) return -1;
    if (c->nins >= FJ_MAX_INS) { fj_fail(c, "too many IR insns"); return -1; }
    c->ins[c->nins].op = op;
    c->ins[c->nins].flags = flags;
    c->ins[c->nins].a = a;
    c->ins[c->nins].b = b;
    c->ins[c->nins].imm = imm;
    return c->nins++;
}

static void
fj_emit_lbl(struct fj_comp *c, int lbl)
{
    fj_emit(c, FOP_LABEL, 0, (int16_t)lbl, 0, 0);
}

static int
fj_find_local(struct fj_comp *c, const char *name, size_t len)
{
    int i;
    for (i = 0; i < c->nlocals; i++) {
	if (c->locals[i].nlen == len && memcmp(c->locals[i].name, name, len) == 0) {
	    if (c->locals[i].cond_ended) {
		fj_fail(c, "conditional local escapes branch");
		return -1;
	    }
	    return i;
	}
    }
    return -1;
}

static int
fj_add_local(struct fj_comp *c, const char *name, size_t len, uint8_t kind, uint8_t fprec)
{
    int existing = fj_find_local(c, name, len);
    int is_cond = (c->branch_depth > 0 || c->loop_depth > 0) ? 1 : 0;
    if (c->failed) return -1;
    if (existing >= 0) {
	if (c->locals[existing].kind != kind) {
	    fj_fail(c, "local redeclared with different type");
	    return -1;
	}
	return existing;
    }
    if (is_cond) {
	char tmpn[128];
	int j;
	if (len >= sizeof(tmpn)) { fj_fail(c, "conditional local too long"); return -1; }
	memcpy(tmpn, name, len);
	tmpn[len] = '\0';
	/* Never hoist a conditional local that shadows an existing global or referenced var */
	if (gethashnode2(realparamtab, tmpn) != NULL) {
	    fj_fail(c, "conditional local shadows global");
	    return -1;
	}
	for (j = 0; j < c->ngpms; j++) {
	    if (c->gpm_meta[j].nlen == len && memcmp(c->gpm_meta[j].name, name, len) == 0) {
		fj_fail(c, "conditional local shadows gpm");
		return -1;
	    }
	}
	for (j = 0; j < c->nref_globals; j++) {
	    if (strlen(c->ref_globals[j]) == len && memcmp(c->ref_globals[j], name, len) == 0) {
		fj_fail(c, "conditional local shadows ref");
		return -1;
	    }
	}
    }
    if (c->nlocals >= FJ_MAX_LOCALS) { fj_fail(c, "too many locals"); return -1; }
    {
	uint8_t slot = 0;
	if (kind == LK_INT) {
	    if (c->nints >= FJ_MAX_INTS) { fj_fail(c, "too many int locals"); return -1; }
	    slot = (uint8_t)(c->nints++);
	} else if (kind == LK_FLT) {
	    if (c->nflts >= FJ_MAX_FLTS) { fj_fail(c, "too many flt locals"); return -1; }
	    slot = (uint8_t)(c->nflts++);
	} else if (kind == LK_STR) {
	    if (c->nstrs >= FJ_MAX_STRS) { fj_fail(c, "too many str locals"); return -1; }
	    slot = (uint8_t)(c->nstrs++);
	} else {
	    if (c->narrs >= FJ_MAX_ARRS) { fj_fail(c, "too many arr locals"); return -1; }
	    slot = (uint8_t)(c->narrs++);
	}
	int idx = c->nlocals++;
	c->locals[idx].name = (char *)malloc(len + 1);
	memcpy(c->locals[idx].name, name, len);
	c->locals[idx].name[len] = '\0';
	c->locals[idx].nlen = len;
	c->locals[idx].hv = fj_hash_str(name, len);
	c->locals[idx].kind = kind;
	c->locals[idx].slot = slot;
	c->locals[idx].fprec = fprec ? fprec : 10;
	c->locals[idx].is_cond = (uint8_t)is_cond;
	c->locals[idx].cond_ended = 0;
	fj_emit(c, FOP_LOCAL_LIVE, 0, (int16_t)idx, 0, 0);
	return idx;
    }
}

static void
fj_add_ref_global(struct fj_comp *c, const char *name, size_t len)
{
    int i;
    for (i = 0; i < c->nref_globals; i++) {
	if (strlen(c->ref_globals[i]) == len &&
	    memcmp(c->ref_globals[i], name, len) == 0) {
	    c->ref_last_cold_site[i] = c->ncoldsites;
	    return;
	}
    }
    if (c->nref_globals >= FJ_MAX_REFNAMES) {
	c->fn->reads_unknown_globals = 1;
	return;
    }
    c->ref_globals[c->nref_globals] = (char *)malloc(len + 1);
    memcpy(c->ref_globals[c->nref_globals], name, len);
    c->ref_globals[c->nref_globals][len] = '\0';
    c->ref_last_cold_site[c->nref_globals] = c->ncoldsites;
    c->nref_globals++;
}

static int
fj_intern_gpm(struct fj_comp *c, const char *name, size_t len)
{
    int i;
    for (i = 0; i < c->nlocals; i++) {
	if (c->locals[i].cond_ended && c->locals[i].nlen == len &&
	    memcmp(c->locals[i].name, name, len) == 0) {
	    fj_fail(c, "conditional local escapes branch");
	    return -1;
	}
    }
    /* Reject special magic variables and module/special associative arrays
     * that need full Zsh getter/setter semantics (e.g. mapfile, functions,
     * commands, sysparams, parameters, options, aliases). */
    if ((len == 13 && memcmp(name, "EPOCHREALTIME", 13) == 0) ||
	(len == 12 && memcmp(name, "EPOCHSECONDS", 12) == 0) ||
	(len == 6 && memcmp(name, "RANDOM", 6) == 0) ||
	(len == 7 && memcmp(name, "SECONDS", 7) == 0) ||
	(len == 6 && memcmp(name, "LINENO", 6) == 0) ||
	(len == 6 && memcmp(name, "STATUS", 6) == 0) ||
	(len == 3 && memcmp(name, "IFS", 3) == 0) ||
	(len == 10 && memcmp(name, "pipestatus", 10) == 0) ||
	(len == 5 && memcmp(name, "MATCH", 5) == 0) ||
	(len == 5 && memcmp(name, "match", 5) == 0) ||
	(len == 7 && memcmp(name, "mapfile", 7) == 0) ||
	(len == 10 && memcmp(name, "mapfile_ro", 10) == 0) ||
	(len == 9 && memcmp(name, "functions", 9) == 0) ||
	(len == 13 && memcmp(name, "dis_functions", 13) == 0) ||
	(len == 8 && memcmp(name, "commands", 8) == 0) ||
	(len == 10 && memcmp(name, "parameters", 10) == 0) ||
	(len == 7 && memcmp(name, "options", 7) == 0) ||
	(len == 7 && memcmp(name, "aliases", 7) == 0) ||
	(len == 8 && memcmp(name, "galiases", 8) == 0) ||
	(len == 8 && memcmp(name, "saliases", 8) == 0) ||
	(len == 8 && memcmp(name, "builtins", 8) == 0) ||
	(len == 12 && memcmp(name, "dis_builtins", 12) == 0) ||
	(len == 8 && memcmp(name, "reswords", 8) == 0) ||
	(len == 12 && memcmp(name, "dis_reswords", 12) == 0) ||
	(len == 9 && memcmp(name, "sysparams", 9) == 0) ||
	(len == 7 && memcmp(name, "widgets", 7) == 0) ||
	(len == 8 && memcmp(name, "userdirs", 8) == 0) ||
	(len == 9 && memcmp(name, "nameddirs", 9) == 0) ||
	(len == 7 && memcmp(name, "history", 7) == 0) ||
	(len == 12 && memcmp(name, "historywords", 12) == 0) ||
	(len == 9 && memcmp(name, "funcstack", 9) == 0) ||
	(len == 13 && memcmp(name, "funcfiletrace", 13) == 0) ||
	(len == 9 && memcmp(name, "functrace", 9) == 0) ||
	(len == 15 && memcmp(name, "funcsourcetrace", 15) == 0) ||
	(len == 8 && memcmp(name, "dirstack", 8) == 0) ||
	(len == 7 && memcmp(name, "signals", 7) == 0) ||
	(len == 9 && memcmp(name, "compstate", 9) == 0) ||
	(len == 16 && memcmp(name, "region_highlight", 16) == 0)) {
	fj_fail(c, "special global param");
	return -1;
    }
    /* Also reject any currently-present autoloaded or special/custom associative param */
    if (len < 128) {
	char tmpn[128];
	Param cur;
	memcpy(tmpn, name, len);
	tmpn[len] = '\0';
	cur = (Param)gethashnode2(realparamtab, tmpn);
	if (cur && ((cur->node.flags & PM_AUTOLOAD) ||
		    (PM_TYPE(cur->node.flags) == PM_HASHED &&
		     (cur->gsu.h != &stdhash_gsu ||
		      (cur->node.flags & (PM_SPECIAL | PM_TIED | PM_LEFT |
					  PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER |
					  PM_UPPER)))))) {
	    fj_fail(c, "special/autoload global param");
	    return -1;
	}
    }
    fj_add_ref_global(c, name, len);
    for (i = 0; i < c->ngpms; i++) {
	if (c->gpm_meta[i].nlen == len &&
	    memcmp(c->gpm_meta[i].name, name, len) == 0)
	    return i;
    }
    if (c->ngpms >= FJ_MAX_GPMS) { fj_fail(c, "too many globals"); return -1; }
    i = c->ngpms++;
    c->gpm_meta[i].name = (char *)malloc(len + 1);
    memcpy(c->gpm_meta[i].name, name, len);
    c->gpm_meta[i].name[len] = '\0';
    c->gpm_meta[i].nlen = len;
    c->gpm_meta[i].hv = fj_hash_str(name, len);
    c->gpm_meta[i].is_arr = 0;
    c->gpm_meta[i].is_assoc = 0;
    c->gpm_meta[i].is_written = 0;
    return i;
}

static int
fj_intern_gav(struct fj_comp *c, int gpm_idx)
{
    int i;
    for (i = 0; i < c->ngavs; i++) {
	if (c->gav_gpm_idx[i] == gpm_idx)
	    return i;
    }
    if (c->ngavs >= FJ_MAX_GAVS) { fj_fail(c, "too many numeric arrays"); return -1; }
    i = c->ngavs++;
    c->gav_gpm_idx[i] = gpm_idx;
    c->gpm_meta[gpm_idx].is_arr = 1;
    return i;
}

static int
fj_intern_lit(struct fj_comp *c, const char *s, size_t len)
{
    int i;
    for (i = 0; i < c->nlits; i++) {
	if (c->lit_lens[i] == len && (len == 0 || memcmp(c->lit_strs[i], s, len) == 0))
	    return i;
    }
    if (c->nlits >= FJ_MAX_LITS) { fj_fail(c, "too many literals"); return -1; }
    i = c->nlits++;
    c->lit_strs[i] = (char *)malloc(len + 1);
    if (len) memcpy(c->lit_strs[i], s, len);
    c->lit_strs[i][len] = '\0';
    c->lit_lens[i] = len;
    c->lit_asc[i] = fj_check_plain_ascii(s, len);
    return i;
}

static int
fj_intern_sval(struct fj_comp *c, uint8_t kind, uint8_t flags,
	       int16_t a, int16_t b, int16_t cval)
{
    int i;
    for (i = 0; i < c->nsvals; i++) {
	if (c->svals[i].kind == kind && c->svals[i].flags == flags &&
	    c->svals[i].a == a && c->svals[i].b == b && c->svals[i].c == cval)
	    return i;
    }
    if (c->nsvals >= FJ_MAX_SVALS) { fj_fail(c, "too many svals"); return -1; }
    i = c->nsvals++;
    c->svals[i].kind = kind;
    c->svals[i].flags = flags;
    c->svals[i].a = a;
    c->svals[i].b = b;
    c->svals[i].c = cval;
    return i;
}

static int
fj_intern_bmap(struct fj_comp *c, const struct fj_bmap *bm)
{
    if (c->nbmaps >= FJ_MAX_BMAPS) { fj_fail(c, "too many bmaps"); return -1; }
    c->bmaps[c->nbmaps] = *bm;
    return c->nbmaps++;
}

static int
fj_intern_mfunc(struct fj_comp *c, const char *name, size_t len)
{
    int i;
    for (i = 0; i < c->nmfuncs; i++) {
	if (strlen(c->mfunc_names[i]) == len &&
	    memcmp(c->mfunc_names[i], name, len) == 0)
	    return i;
    }
    if (c->nmfuncs >= FJ_MAX_MFUNCS) { fj_fail(c, "too many mathfuncs"); return -1; }
    i = c->nmfuncs++;
    c->mfunc_names[i] = (char *)malloc(len + 1);
    memcpy(c->mfunc_names[i], name, len);
    c->mfunc_names[i][len] = '\0';
    return i;
}

static int
fj_alloc_tint(struct fj_comp *c)
{
    if (c->ntints >= FJ_MAX_TINTS) { fj_fail(c, "too many temp ints"); return 0; }
    return c->ntints++;
}

static int
fj_alloc_tflt(struct fj_comp *c)
{
    if (c->ntflts >= 8) { fj_fail(c, "too many temp flts"); return 0; }
    return c->ntflts++;
}

static int
fj_alloc_tnum(struct fj_comp *c)
{
    if (c->ntnums >= 8) { fj_fail(c, "too many temp nums"); return 0; }
    return c->ntnums++;
}

/* =========================================================================
 * Literal Decoding & 256-Bit Pattern Parser
 * ========================================================================= */

/* Expand Zsh $'...' (stored in wordcode as String Snull <escapes> Snull)
 * using Zsh's own getkeystring(GETKEYS_DOLLARS_QUOTE). Advances *pp past
 * the closing Snull and appends the metafied result to out[n..cap-1]. */
static int
fj_expand_dollar_quote(const char **pp, char *out, size_t cap, size_t *n_p)
{
    const char *p = *pp;
    int consumed = 0;
    char *t;
    size_t tl;

    if (p[0] != String || p[1] != Snull)
	return 0;
    pushheap();
    t = getkeystring(dupstring(p + 2), &consumed, GETKEYS_DOLLARS_QUOTE, NULL);
    if (!t) {
	popheap();
	return 0;
    }
    remnulargs(t);
    untokenize(t);
    tl = strlen(t);
    if (*n_p + tl >= cap) {
	popheap();
	return 0;
    }
    if (tl)
	memcpy(out + *n_p, t, tl);
    *n_p += tl;
    popheap();
    *pp = p + 2 + consumed;
    return 1;
}

/* Decode a raw tokenized word into a plain metafied literal string if it
 * contains NO expansions or active pattern tokens (only quotes/backslashes/literals).
 * Returns 1 on success, 0 if dynamic/pattern tokens present. */
static int
fj_decode_literal(const char *raw, char *out, size_t cap, size_t *len_out)
{
    const char *p = raw;
    size_t n = 0;
    int in_sq = 0, in_dq = 0;

    while (*p) {
	unsigned char uc = (unsigned char)*p;
	if (uc == (unsigned char)String && p[1] == Snull) {
	    if (!fj_expand_dollar_quote(&p, out, cap, &n))
		return 0;
	    continue;
	}
	if (uc == (unsigned char)Meta && p[1]) {
	    if (n + 2 >= cap) return 0;
	    out[n++] = *p++;
	    out[n++] = *p++;
	    continue;
	}
	if (uc == (unsigned char)Snull) { in_sq = !in_sq; p++; continue; }
	if (uc == (unsigned char)Dnull) { in_dq = !in_dq; p++; continue; }
	if (uc == (unsigned char)Bnull) {
	    p++;
	    if (!*p) break;
	    if (*p == Meta && p[1]) {
		if (n + 2 >= cap) return 0;
		out[n++] = *p++;
		out[n++] = *p++;
	    } else {
		if (n + 1 >= cap) return 0;
		out[n++] = *p++;
	    }
	    continue;
	}
	if (uc == (unsigned char)Nularg) { p++; continue; }
	if (uc == (unsigned char)Dash) {
	    if (n + 1 >= cap) return 0;
	    out[n++] = '-';
	    p++;
	    continue;
	}
	if (itok(uc)) {
	    /* Active token (String, Qstring, Star, Inbrack, etc.) */
	    return 0;
	}
	if (n + 1 >= cap) return 0;
	out[n++] = (char)uc;
	p++;
    }
    if (in_sq || in_dq) return 0;
    out[n] = '\0';
    *len_out = n;
    return 1;
}

/* Strict literal pattern decoder for ${var#pat} / ${var%pat} strips.
 * Rejects ALL tokens and ALL ASCII glob/quoting metacharacters (which Zsh
 * leaves untokenized inside double-quoted "${var#* }", "${var%:*}", etc.)
 * as well as Meta bytes; allows $'...' when its expanded bytes are non-Meta. */
static int
fj_decode_strip_lit(const char *raw, size_t raw_len, char *out, size_t cap, size_t *len_out)
{
    const char *p = raw, *end = raw + raw_len;
    size_t n = 0;

    while (p < end) {
	unsigned char uc = (unsigned char)*p;
	if (uc == (unsigned char)String && p + 1 < end && p[1] == Snull) {
	    size_t prev_n = n, k;
	    const char *q = p;
	    if (!fj_expand_dollar_quote(&q, out, cap, &n) || q > end)
		return 0;
	    for (k = prev_n; k < n; k++) {
		if ((unsigned char)out[k] == (unsigned char)Meta)
		    return 0;
	    }
	    p = q;
	    continue;
	}
	if (uc == (unsigned char)Nularg) { p++; continue; }
	if (uc == (unsigned char)Dash) {
	    if (n + 1 >= cap) return 0;
	    out[n++] = '-';
	    p++;
	    continue;
	}
	if (uc == (unsigned char)Meta || itok(uc))
	    return 0;
	if (uc == '*' || uc == '?' || uc == '[' || uc == ']' ||
	    uc == '(' || uc == ')' || uc == '|' || uc == '~' ||
	    uc == '^' || uc == '#' || uc == '<' || uc == '>' ||
	    uc == '\\' || uc == '\'' || uc == '"')
	    return 0;
	if (n + 1 >= cap) return 0;
	out[n++] = (char)uc;
	p++;
    }
    out[n] = '\0';
    *len_out = n;
    return 1;
}

static int
fj_is_all_digits(const char *s)
{
    if (!s || !*s) return 0;
    while (*s) {
	if (*s < '0' || *s > '9') return 0;
	s++;
    }
    return 1;
}

/* Returns 1 if word contains no '$' / String / Qstring so it can be compiled
 * directly as a static math expression for numeric locals. */
static int
fj_word_has_no_dollar(const char *raw)
{
    const char *p = raw;
    while (*p) {
	unsigned char uc = (unsigned char)*p;
	if (uc == (unsigned char)Meta && p[1]) { p += 2; continue; }
	if (uc == (unsigned char)String || uc == (unsigned char)Qstring || uc == '$')
	    return 0;
	p++;
    }
    return 1;
}

static int
fj_word_is_math_empty(const char *raw)
{
    const char *p = raw;
    while (*p) {
	unsigned char uc = (unsigned char)*p;
	if (uc == ' ' || uc == '\t' || uc == '\n' || uc == '\r' ||
	    uc == (unsigned char)Snull || uc == (unsigned char)Dnull ||
	    uc == (unsigned char)Nularg) {
	    p++;
	    continue;
	}
	return 0;
    }
    return 1;
}

static inline void
fj_bmap_set_bit(struct fj_bmap *bm, unsigned char b)
{
    bm->bits[b >> 6] |= (1ULL << (b & 63));
}

/* Read one literal byte inside a [...] character class in tokenized Zsh wordcode. */
static int
fj_read_class_byte(const char **pp, unsigned char *out)
{
    const char *p = *pp;
    while (*p == Snull || *p == Dnull) p++;
    if (!*p || *p == Outbrack || *p == ']') return 0;
    if (*p == Bnull) {
	p++;
	if (!*p) return 0;
	if (*p == Meta && p[1]) {
	    *out = (unsigned char)(p[1] ^ 32);
	    *pp = p + 2;
	    return 1;
	}
	*out = (unsigned char)*p++;
	*pp = p;
	return 1;
    }
    if (*p == Meta && p[1]) {
	*out = (unsigned char)(p[1] ^ 32);
	*pp = p + 2;
	return 1;
    }
    if (*p == Dash) { *out = '-'; *pp = p + 1; return 1; }
    if (*p == Tilde) { *out = '~'; *pp = p + 1; return 1; }
    if (itok(*p)) return 0;
    *out = (unsigned char)*p++;
    *pp = p;
    return 1;
}

/* Parse a Zsh pattern word into a fj_bmap (returns 1 on match, 0 if unsupported). */
static int
fj_parse_pattern(struct fj_comp *c, const char *raw, struct fj_bmap *out)
{
    char expbuf[512];
    const char *p = raw;
    memset(out, 0, sizeof(*out));

    /* Pre-expand any $'...' (String Snull ... Snull) segments into Snull <metafied> Snull */
    if (strchr(raw, String)) {
	const char *s = raw;
	size_t n = 0;
	while (*s) {
	    if (*s == String && s[1] == Snull) {
		if (n + 2 >= sizeof(expbuf)) return 0;
		expbuf[n++] = Snull;
		if (!fj_expand_dollar_quote(&s, expbuf, sizeof(expbuf) - 2, &n))
		    return 0;
		expbuf[n++] = Snull;
	    } else {
		if (n + 1 >= sizeof(expbuf)) return 0;
		expbuf[n++] = *s++;
	    }
	}
	expbuf[n] = '\0';
	p = expbuf;
    }

    /* Pure wildcard * */
    if (p[0] == Star && p[1] == '\0') {
	out->kind = BM_WILDCARD;
	return 1;
    }

    /* [[:space:]] */
    if ((p[0] == Inbrack || p[0] == '[') &&
	memcmp(p + 1, "[:space:]", 9) == 0 &&
	(p[10] == Outbrack || p[10] == ']') && p[11] == '\0') {
	out->kind = BM_SPACE_CHAR;
	return 1;
    }

    /* (a|b|...) literal alternation */
    if (p[0] == Inpar) {
	const char *q = p + 1;
	char buf[256];
	int nalts = 0;
	while (*q && *q != Outpar) {
	    size_t n = 0;
	    while (*q && *q != Bar && *q != Outpar) {
		if (*q == Snull || *q == Dnull) { q++; continue; }
		if (*q == Bnull && q[1]) {
		    q++;
		    if (*q == Meta && q[1]) {
			if (n + 2 >= sizeof(buf)) return 0;
			buf[n++] = *q++; buf[n++] = *q++;
		    } else {
			if (n + 1 >= sizeof(buf)) return 0;
			buf[n++] = *q++;
		    }
		    continue;
		}
		if (*q == Meta && q[1]) {
		    if (n + 2 >= sizeof(buf)) return 0;
		    buf[n++] = *q++; buf[n++] = *q++;
		    continue;
		}
		if (itok(*q)) return 0;
		if (n + 1 >= sizeof(buf)) return 0;
		buf[n++] = *q++;
	    }
	    if (nalts >= 8) return 0;
	    out->alt_lits[nalts++] = (int16_t)fj_intern_lit(c, buf, n);
	    if (*q == Bar) q++;
	}
	if (*q == Outpar && q[1] == '\0' && nalts > 0) {
	    out->kind = BM_ALT_LITS;
	    out->n_alts = (int16_t)nalts;
	    return 1;
	}
	return 0;
    }

    /* *<single literal byte>* -> BM_BYTE */
    if (p[0] == Star) {
	const char *q = p + 1;
	char lbuf[64];
	size_t llen = 0;
	const char *end_star = NULL;
	/* Check if ends with Star and interior is a single literal byte */
	const char *scan = q;
	while (*scan) {
	    if (*scan == Star && scan[1] == '\0') { end_star = scan; break; }
	    scan++;
	}
	if (end_star && end_star > q) {
	    char tmp[64];
	    size_t ilen = (size_t)(end_star - q);
	    if (ilen < sizeof(tmp)) {
		memcpy(tmp, q, ilen);
		tmp[ilen] = '\0';
		if (fj_decode_literal(tmp, lbuf, sizeof(lbuf), &llen)) {
		    if (llen == 1) {
			out->kind = BM_BYTE;
			out->match_byte = (unsigned char)lbuf[0];
			return 1;
		    } else if (llen == 2 && lbuf[0] == Meta) {
			out->kind = BM_BYTE;
			out->match_byte = (unsigned char)(lbuf[1] ^ 32);
			return 1;
		    }
		}
	    }
	}
	/* *<literal> -> BM_SUFFIX */
	if (!end_star) {
	    char lbuf2[256];
	    size_t ll2 = 0;
	    if (fj_decode_literal(q, lbuf2, sizeof(lbuf2), &ll2)) {
		out->kind = BM_SUFFIX;
		out->lit_idx = (int16_t)fj_intern_lit(c, lbuf2, ll2);
		return 1;
	    }
	}
    }

    /* <literal>* -> BM_PREFIX */
    {
	size_t rlen = strlen(p);
	if (rlen >= 2 && p[rlen - 1] == Star) {
	    char tmp[256], lbuf[256];
	    size_t ll = 0;
	    if (rlen - 1 < sizeof(tmp)) {
		memcpy(tmp, p, rlen - 1);
		tmp[rlen - 1] = '\0';
		if (fj_decode_literal(tmp, lbuf, sizeof(lbuf), &ll)) {
		    out->kind = BM_PREFIX;
		    out->lit_idx = (int16_t)fj_intern_lit(c, lbuf, ll);
		    return 1;
		}
	    }
	}
    }

    /* [class], [^class], *[class]*, *[^class]* (full 256-bit byte class!) */
    {
	int lead_star = 0, trail_star = 0, negated = 0;
	if (*p == Star) { lead_star = 1; p++; }
	if (*p != Inbrack && *p != '[') return 0;
	p++;
	if (*p == Hat || *p == '^' || *p == Bang || *p == '!') {
	    negated = 1;
	    p++;
	}
	if (!*p || *p == Outbrack || *p == ']') return 0;
	while (*p && *p != Outbrack && *p != ']') {
	    unsigned char c1, c2;
	    while (*p == Snull || *p == Dnull) p++;
	    if (*p == Outbrack || *p == ']') break;
	    /* Handle [:alpha:] / [:space:] / [:digit:] under nomultibyte */
	    if (*p == '[' && p[1] == ':') {
		if (c->cur_nomb && memcmp(p, "[:alpha:]", 9) == 0) {
		    unsigned int b;
		    for (b = 'a'; b <= 'z'; b++) fj_bmap_set_bit(out, (unsigned char)b);
		    for (b = 'A'; b <= 'Z'; b++) fj_bmap_set_bit(out, (unsigned char)b);
		    p += 9;
		    continue;
		}
		if (c->cur_nomb && memcmp(p, "[:digit:]", 9) == 0) {
		    unsigned int b;
		    for (b = '0'; b <= '9'; b++) fj_bmap_set_bit(out, (unsigned char)b);
		    p += 9;
		    continue;
		}
		if (c->cur_nomb && memcmp(p, "[:space:]", 9) == 0) {
		    fj_bmap_set_bit(out, ' '); fj_bmap_set_bit(out, '\t');
		    fj_bmap_set_bit(out, '\n'); fj_bmap_set_bit(out, '\r');
		    fj_bmap_set_bit(out, '\v'); fj_bmap_set_bit(out, '\f');
		    p += 9;
		    continue;
		}
		return 0;
	    }
	    if (*p == '[' && (p[1] == '=' || p[1] == '.'))
		return 0;
	    if (!fj_read_class_byte(&p, &c1))
		return 0;
	    while (*p == Snull || *p == Dnull) p++;
	    if ((*p == '-' || *p == Dash) && p[1] && p[1] != Outbrack && p[1] != ']') {
		p++;
		if (!fj_read_class_byte(&p, &c2))
		    return 0;
		if (c1 > c2) return 0;
		{
		    unsigned int b;
		    for (b = c1; b <= c2; b++)
			fj_bmap_set_bit(out, (unsigned char)b);
		}
	    } else {
		fj_bmap_set_bit(out, c1);
	    }
	    while (*p == Snull || *p == Dnull) p++;
	}
	if (*p != Outbrack && *p != ']') return 0;
	p++;
	if (*p == Star) { trail_star = 1; p++; }
	if (*p != '\0') return 0;

	if (lead_star != trail_star)
	    return 0;
	/* If non-ASCII bytes are in class and multibyte is active, reject (needs UTF-8 collation/chars) */
	if (!c->cur_nomb && (out->bits[2] != 0 || out->bits[3] != 0))
	    return 0;
	out->negated = (uint8_t)negated;
	if (!lead_star) {
	    out->kind = BM_SINGLE_CLASS;
	} else {
	    out->kind = negated ? BM_ANY_NOT : BM_ANY_IN;
	    if (negated && out->bits[0] == 0xffffffff00000000ULL &&
		out->bits[1] == 0x7fffffffffffffffULL &&
		out->bits[2] == 0 && out->bits[3] == 0)
		out->is_print_ascii = 1;
	}
	return 1;
    }
}

/* =========================================================================
 * Recursive-Descent Zsh Math Expression Compiler -> Super-IR
 * ========================================================================= */

struct fj_math_p {
    struct fj_comp *c;
    const char *p;
};

static int fj_math_expr(struct fj_math_p *m);
static int fj_math_assign(struct fj_math_p *m);
static int fj_compile_sval(struct fj_comp *c, const char *raw, int htok);

static inline char
fj_math_ch(const char *p)
{
    unsigned char uc = (unsigned char)*p;
    switch (uc) {
    case (unsigned char)Dash:   return '-';
    case (unsigned char)Star:   return '*';
    case (unsigned char)Inpar:  return '(';
    case (unsigned char)Outpar: return ')';
    case (unsigned char)Inbrack:return '[';
    case (unsigned char)Outbrack:return ']';
    case (unsigned char)Bar:    return '|';
    case (unsigned char)Hat:    return '^';
    case (unsigned char)Quest:  return '?';
    case (unsigned char)Tilde:  return '~';
    case (unsigned char)Inang:  return '<';
    case (unsigned char)Outang: return '>';
    case (unsigned char)Bang:   return '!';
    case (unsigned char)Equals: return '=';
    case (unsigned char)Comma:  return ',';
    case (unsigned char)Pound:  return '#';
    default:                    return (char)uc;
    }
}

static void
fj_math_skip(struct fj_math_p *m)
{
    while (*m->p) {
	unsigned char uc = (unsigned char)*m->p;
	if (uc == ' ' || uc == '\t' || uc == '\n' || uc == '\r' ||
	    uc == (unsigned char)Snull || uc == (unsigned char)Dnull ||
	    uc == (unsigned char)Bnull || uc == (unsigned char)Nularg) {
	    m->p++;
	    continue;
	}
	break;
    }
}

static inline int
fj_math_peek(struct fj_math_p *m)
{
    fj_math_skip(m);
    if (!*m->p) return 0;
    return (unsigned char)fj_math_ch(m->p);
}

static inline int
fj_math_peek2(struct fj_math_p *m, char c0, char c1)
{
    fj_math_skip(m);
    if (!m->p[0] || !m->p[1]) return 0;
    return fj_math_ch(m->p) == c0 && fj_math_ch(m->p + 1) == c1;
}

static inline int
fj_math_peek3(struct fj_math_p *m, char c0, char c1, char c2)
{
    fj_math_skip(m);
    if (!m->p[0] || !m->p[1] || !m->p[2]) return 0;
    return fj_math_ch(m->p) == c0 && fj_math_ch(m->p + 1) == c1 &&
	   fj_math_ch(m->p + 2) == c2;
}

/* Lvalue target inside math expressions */
struct fj_mlval {
    int kind; /* 0=LINT, 1=LFLT, 2=GNUM, 3=GAV, 4=LSTR, 5=LARR */
    int slot; /* local slot, gpm_idx, or gav_idx */
    int has_idx; /* for GAV/LARR: index already pushed on stack */
};

static int
fj_math_load_lval(struct fj_comp *c, const struct fj_mlval *lv)
{
    switch (lv->kind) {
    case 0: fj_emit(c, FOP_LOAD_LINT, 0, (int16_t)lv->slot, 0, 0); return VT_INT;
    case 1: fj_emit(c, FOP_LOAD_LFLT, 0, (int16_t)lv->slot, 0, 0); return VT_FLT;
    case 2: fj_emit(c, FOP_LOAD_GNUM, 0, (int16_t)lv->slot, 0, 0); return VT_NUM;
    case 3: fj_emit(c, FOP_LOAD_GAV, 0, (int16_t)lv->slot, 0, 0); return VT_NUM;
    case 4: fj_emit(c, FOP_LOAD_LSTR_NUM, 0, (int16_t)lv->slot, 0, 0); return VT_NUM;
    case 5: fj_emit(c, FOP_LOAD_LARR_NUM, 0, (int16_t)lv->slot, 0, 0); return VT_NUM;
    }
    return VT_NUM;
}

static int
fj_math_store_lval(struct fj_comp *c, const struct fj_mlval *lv, int keep)
{
    switch (lv->kind) {
    case 0: fj_emit(c, FOP_STORE_LINT, (uint8_t)keep, (int16_t)lv->slot, 0, 0); return VT_INT;
    case 1: fj_emit(c, FOP_STORE_LFLT, (uint8_t)keep, (int16_t)lv->slot, 0, 0); return VT_FLT;
    case 2:
	c->gpm_meta[lv->slot].is_written = 1;
	fj_emit(c, FOP_STORE_GNUM, (uint8_t)keep, (int16_t)lv->slot, 0, 0);
	return VT_NUM;
    case 3:
	c->gpm_meta[c->gav_gpm_idx[lv->slot]].is_written = 1;
	fj_emit(c, FOP_STORE_GAV, (uint8_t)keep, (int16_t)lv->slot, 0, 0);
	return VT_NUM;
    default:
	fj_fail(c, "unsupported math lval store");
	return VT_NUM;
    }
}

static int
fj_math_resolve_var(struct fj_comp *c, const char *name, size_t len,
		    int has_sub, struct fj_mlval *out)
{
    int li = fj_find_local(c, name, len);
    if (li >= 0) {
	if (has_sub) {
	    if (c->locals[li].kind != LK_ARR) {
		fj_fail(c, "subscript on non-array local in math");
		return 0;
	    }
	    out->kind = 5;
	    out->slot = c->locals[li].slot;
	    out->has_idx = 1;
	    return 1;
	}
	if (c->locals[li].kind == LK_INT) { out->kind = 0; out->slot = c->locals[li].slot; out->has_idx = 0; return 1; }
	if (c->locals[li].kind == LK_FLT) { out->kind = 1; out->slot = c->locals[li].slot; out->has_idx = 0; return 1; }
	if (c->locals[li].kind == LK_STR) { out->kind = 4; out->slot = c->locals[li].slot; out->has_idx = 0; return 1; }
	fj_fail(c, "bare local array in math");
	return 0;
    }
    if (len == 4 && memcmp(name, "ARGC", 4) == 0 && !has_sub) {
	out->kind = -1; /* special marker for ARGC */
	return 1;
    }
    {
	int gi = fj_intern_gpm(c, name, len);
	if (gi < 0) return 0;
	if (has_sub) {
	    Param cur_pm = psh_pm_resolve_std(c->gpm_meta[gi].name,
					      c->gpm_meta[gi].nlen,
					      c->gpm_meta[gi].hv);
	    if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_HASHED) {
		fj_fail(c, "assoc subscript in math");
		return 0;
	    }
	    int gav = fj_intern_gav(c, gi);
	    if (gav < 0) return 0;
	    out->kind = 3;
	    out->slot = gav;
	    out->has_idx = 1;
	    return 1;
	}
	out->kind = 2;
	out->slot = gi;
	out->has_idx = 0;
	return 1;
    }
}

static int
fj_math_primary(struct fj_math_p *m)
{
    struct fj_comp *c = m->c;
    unsigned char rawc;
    char ch;

    fj_math_skip(m);
    if (c->failed || !*m->p) { fj_fail(c, "unexpected end of math"); return VT_INT; }

    rawc = (unsigned char)*m->p;
    ch = fj_math_ch(m->p);

    /* Parenthesized sub-expression */
    if (ch == '(') {
	int vt;
	m->p++;
	vt = fj_math_expr(m);
	if (fj_math_peek(m) != ')') { fj_fail(c, "missing ')' in math"); return VT_INT; }
	m->p++;
	return vt;
    }

    /* Numeric literal (int, hex, float) */
    if ((ch >= '0' && ch <= '9') ||
	(ch == '.' && m->p[1] >= '0' && m->p[1] <= '9')) {
	const char *start = m->p;
	int is_flt = 0;
	if (ch == '0' && (m->p[1] == 'x' || m->p[1] == 'X')) {
	    char *ep = NULL;
	    unsigned long long uv = strtoull(start, &ep, 16);
	    if (!ep || ep == start) { fj_fail(c, "bad hex literal"); return VT_INT; }
	    m->p = ep;
	    fj_emit(c, FOP_PUSH_I, 0, 0, 0, (int64_t)(zlong)uv);
	    return VT_INT;
	}
	while (*m->p >= '0' && *m->p <= '9') m->p++;
	if (*m->p == '.') {
	    is_flt = 1;
	    m->p++;
	    while (*m->p >= '0' && *m->p <= '9') m->p++;
	}
	if (*m->p == 'e' || *m->p == 'E') {
	    is_flt = 1;
	    m->p++;
	    if (fj_math_ch(m->p) == '+' || fj_math_ch(m->p) == '-') m->p++;
	    while (*m->p >= '0' && *m->p <= '9') m->p++;
	}
	if (fj_math_ch(m->p) == '#') { fj_fail(c, "base#num unsupported in fjit math"); return VT_INT; }
	if (is_flt) {
	    char buf[64];
	    size_t len = (size_t)(m->p - start);
	    double dv;
	    int64_t bits;
	    if (len >= sizeof(buf)) { fj_fail(c, "float lit too long"); return VT_FLT; }
	    memcpy(buf, start, len);
	    buf[len] = '\0';
	    dv = strtod(buf, NULL);
	    memcpy(&bits, &dv, 8);
	    fj_emit(c, FOP_PUSH_F, 0, 0, 0, bits);
	    return VT_FLT;
	} else {
	    char buf[64];
	    size_t len = (size_t)(m->p - start);
	    zlong iv;
	    if (len >= sizeof(buf)) { fj_fail(c, "int lit too long"); return VT_INT; }
	    memcpy(buf, start, len);
	    buf[len] = '\0';
	    iv = (zlong)strtoll(buf, NULL, 10);
	    fj_emit(c, FOP_PUSH_I, 0, 0, 0, (int64_t)iv);
	    return VT_INT;
	}
    }

    /* Tokenized parameter expansions inside math: $#, $#var, $1..$64, $var, ${#var}, ${(m)#var}, ${#arr} */
    if (rawc == (unsigned char)String || rawc == (unsigned char)Qstring || rawc == '$') {
	m->p++;
	if (fj_math_ch(m->p) == '#') {
	    m->p++;
	    if (fj_is_ident_start((unsigned char)*m->p)) {
		const char *st = m->p;
		size_t nlen;
		int li;
		while (fj_is_ident_char((unsigned char)*m->p)) m->p++;
		nlen = (size_t)(m->p - st);
		if (fj_math_ch(m->p) == '[') {
		    fj_fail(c, "unsupported $#var[...] in math");
		    return VT_INT;
		}
		li = fj_find_local(c, st, nlen);
		if (li >= 0) {
		    if (c->locals[li].kind == LK_ARR) {
			fj_emit(c, FOP_LOAD_LARR_LEN, 0,
				(int16_t)c->locals[li].slot, 0, 0);
			return VT_INT;
		    }
		    {
			int sv = (c->locals[li].kind == LK_STR)
			    ? fj_intern_sval(c, SV_LSTR, 0, (int16_t)c->locals[li].slot, 0, 0)
			    : (c->locals[li].kind == LK_INT)
			    ? fj_intern_sval(c, SV_LINT, 0, (int16_t)c->locals[li].slot, 0, 0)
			    : fj_intern_sval(c, SV_LFLT, 0, (int16_t)c->locals[li].slot, 0, 0);
			fj_emit(c, FOP_LOAD_SLEN, 0, (int16_t)sv, 0, 0);
			return VT_INT;
		    }
		} else {
		    int gi = fj_intern_gpm(c, st, nlen);
		    if (gi < 0) return VT_INT;
		    fj_emit(c, FOP_LOAD_GARR_LEN, 0, (int16_t)gi, 0, 0);
		    return VT_INT;
		}
	    }
	    if ((*m->p >= '0' && *m->p <= '9') || *m->p == '@' || *m->p == '*' ||
		*m->p == '?' || *m->p == '#' || *m->p == '$' || *m->p == '!' ||
		*m->p == Star || *m->p == Quest || *m->p == Pound || *m->p == Bang) {
		fj_fail(c, "unsupported $#special in math");
		return VT_INT;
	    }
	    fj_emit(c, FOP_LOAD_ARGC, 0, 0, 0, 0);
	    return VT_INT;
	}
	if (*m->p >= '1' && *m->p <= '9') {
	    int idx1 = 0;
	    while (*m->p >= '0' && *m->p <= '9') {
		idx1 = idx1 * 10 + (*m->p++ - '0');
		if (idx1 > 64) { fj_fail(c, "positional arg > 64 in math"); return VT_INT; }
	    }
	    if (fj_math_ch(m->p) == '[') {
		fj_fail(c, "subscripted positional arg in math");
		return VT_INT;
	    }
	    fj_emit(c, FOP_LOAD_ARG_NUM, 0, (int16_t)idx1, 0, 0);
	    return VT_NUM;
	}
	if (*m->p == Inbrace || *m->p == '{') {
	    int is_mwidth = 0;
	    m->p++;
	    if ((*m->p == Inpar || *m->p == '(') && m->p[1] == 'm' &&
		(m->p[2] == Outpar || m->p[2] == ')')) {
		is_mwidth = 1;
		m->p += 3;
	    }
	    if (fj_math_ch(m->p) == '#') {
		const char *st;
		size_t nlen;
		m->p++;
		if (*m->p >= '1' && *m->p <= '9' &&
		    (m->p[1] == Outbrace || m->p[1] == '}')) {
		    int idx1 = *m->p++ - '0';
		    int sv = fj_intern_sval(c, SV_ARG, 0, (int16_t)idx1, 0, 0);
		    m->p++;
		    fj_emit(c, is_mwidth ? FOP_LOAD_MLEN : FOP_LOAD_SLEN,
			    0, (int16_t)sv, 0, 0);
		    return VT_INT;
		}
		if (!fj_is_ident_start((unsigned char)*m->p)) {
		    fj_fail(c, "unsupported ${#...} in math");
		    return VT_INT;
		}
		st = m->p;
		while (fj_is_ident_char((unsigned char)*m->p)) m->p++;
		nlen = (size_t)(m->p - st);
		if (*m->p != Outbrace && *m->p != '}') {
		    fj_fail(c, "unsupported ${#var...} in math");
		    return VT_INT;
		}
		m->p++;
		{
		    int li = fj_find_local(c, st, nlen);
		    if (li >= 0) {
			if (c->locals[li].kind == LK_ARR) {
			    fj_emit(c, FOP_LOAD_LARR_LEN, 0,
				    (int16_t)c->locals[li].slot, 0, 0);
			    return VT_INT;
			}
			int sv = (c->locals[li].kind == LK_STR)
			    ? fj_intern_sval(c, SV_LSTR, 0, (int16_t)c->locals[li].slot, 0, 0)
			    : (c->locals[li].kind == LK_INT)
			    ? fj_intern_sval(c, SV_LINT, 0, (int16_t)c->locals[li].slot, 0, 0)
			    : fj_intern_sval(c, SV_LFLT, 0, (int16_t)c->locals[li].slot, 0, 0);
			fj_emit(c, is_mwidth ? FOP_LOAD_MLEN : FOP_LOAD_SLEN,
				0, (int16_t)sv, 0, 0);
			return VT_INT;
		    } else {
			int gi = fj_intern_gpm(c, st, nlen);
			if (gi < 0) return VT_INT;
			if (!is_mwidth) {
			    fj_emit(c, FOP_LOAD_GARR_LEN, 0, (int16_t)gi, 0, 0);
			    return VT_INT;
			}
			{
			    int sv = fj_intern_sval(c, SV_GVAR, 0, (int16_t)gi, 0, 0);
			    fj_emit(c, FOP_LOAD_MLEN, 0, (int16_t)sv, 0, 0);
			    return VT_INT;
			}
		    }
		}
	    }
	    fj_fail(c, "unsupported ${...} in math");
	    return VT_INT;
	}
	if (fj_is_ident_start((unsigned char)*m->p)) {
	    const char *st = m->p;
	    size_t nlen;
	    struct fj_mlval lv;
	    while (fj_is_ident_char((unsigned char)*m->p)) m->p++;
	    nlen = (size_t)(m->p - st);
	    if (fj_math_ch(m->p) == '[') {
		fj_fail(c, "unsupported $var[...] in math");
		return VT_INT;
	    }
	    if (!fj_math_resolve_var(c, st, nlen, 0, &lv)) return VT_NUM;
	    if (lv.kind == -1) { fj_emit(c, FOP_LOAD_ARGC, 0, 0, 0, 0); return VT_INT; }
	    return fj_math_load_lval(c, &lv);
	}
	fj_fail(c, "unsupported $ in math");
	return VT_INT;
    }

    /* Identifier: mathfunc call, variable, or array[expr], with optional postfix ++/-- */
    if (fj_is_ident_start(rawc)) {
	const char *st = m->p;
	size_t nlen;
	while (fj_is_ident_char((unsigned char)*m->p)) m->p++;
	nlen = (size_t)(m->p - st);
	fj_math_skip(m);

	/* Math function call: name(arg1, ...) */
	if (fj_math_ch(m->p) == '(') {
	    int mf_idx = fj_intern_mfunc(c, st, nlen);
	    int argc = 0;
	    m->p++;
	    if (fj_math_peek(m) != ')') {
		for (;;) {
		    fj_math_assign(m);
		    argc++;
		    if (argc > 4) { fj_fail(c, "too many mathfunc args"); return VT_NUM; }
		    if (fj_math_peek(m) == ',') { m->p++; continue; }
		    break;
		}
	    }
	    if (fj_math_peek(m) != ')') { fj_fail(c, "missing ')' in mathfunc"); return VT_NUM; }
	    m->p++;
	    fj_emit(c, FOP_MFUNC, 0, (int16_t)mf_idx, argc, 0);
	    if (nlen == 3 && memcmp(st, "int", 3) == 0)
		return VT_INT;
	    if ((nlen == 4 && (memcmp(st, "sqrt", 4) == 0 || memcmp(st, "fabs", 4) == 0 ||
			       memcmp(st, "ceil", 4) == 0 || memcmp(st, "atan", 4) == 0)) ||
		(nlen == 5 && memcmp(st, "floor", 5) == 0) ||
		(nlen == 3 && (memcmp(st, "sin", 3) == 0 || memcmp(st, "cos", 3) == 0 ||
			       memcmp(st, "tan", 3) == 0 || memcmp(st, "log", 3) == 0 ||
			       memcmp(st, "exp", 3) == 0)))
		return VT_FLT;
	    return VT_NUM;
	}

	/* Variable or Array[expr] */
	{
	    int has_sub = 0;
	    struct fj_mlval lv;
	    if (fj_math_ch(m->p) == '[') {
		has_sub = 1;
		m->p++;
		fj_math_expr(m);
		if (fj_math_peek(m) != ']') { fj_fail(c, "missing ']' in math"); return VT_NUM; }
		m->p++;
	    }
	    if (!fj_math_resolve_var(c, st, nlen, has_sub, &lv))
		return VT_NUM;
	    if (lv.kind == -1) {
		fj_emit(c, FOP_LOAD_ARGC, 0, 0, 0, 0);
		return VT_INT;
	    }
	    /* Check postfix ++ / -- */
	    if (!has_sub && (fj_math_peek2(m, '+', '+') || fj_math_peek2(m, '-', '-'))) {
		int delta = (fj_math_ch(m->p) == '+') ? 1 : -1;
		m->p += 2;
		if (lv.kind == 0) {
		    /* Fast inline post-inc/dec on local int */
		    fj_emit(c, FOP_INC_LINT, 3 /* post | keep */,
			    (int16_t)lv.slot, delta, 0);
		    return VT_INT;
		}
		{
		    int vt = fj_math_load_lval(c, &lv);
		    fj_emit(c, FOP_DUP, 0, 0, 0, 0);
		    fj_emit(c, FOP_PUSH_I, 0, 0, 0, delta);
		    fj_emit(c, FOP_ADD, 0, 0, 0, 0);
		    fj_math_store_lval(c, &lv, 0);
		    return vt;
		}
	    }
	    return fj_math_load_lval(c, &lv);
	}
    }

    fj_fail(c, "unexpected token in math primary");
    return VT_INT;
}

static int
fj_math_unary(struct fj_math_p *m)
{
    struct fj_comp *c = m->c;
    fj_math_skip(m);
    if (fj_math_peek2(m, '+', '+') || fj_math_peek2(m, '-', '-')) {
	int delta = (fj_math_ch(m->p) == '+') ? 1 : -1;
	const char *st;
	size_t nlen;
	struct fj_mlval lv;
	m->p += 2;
	fj_math_skip(m);
	if (!fj_is_ident_start((unsigned char)*m->p)) {
	    fj_fail(c, "bad prefix ++/-- target");
	    return VT_INT;
	}
	st = m->p;
	while (fj_is_ident_char((unsigned char)*m->p)) m->p++;
	nlen = (size_t)(m->p - st);
	if (fj_math_peek(m) == '[') { fj_fail(c, "prefix ++ on array"); return VT_NUM; }
	if (!fj_math_resolve_var(c, st, nlen, 0, &lv) || lv.kind == -1) {
	    fj_fail(c, "bad prefix ++/-- var");
	    return VT_INT;
	}
	if (lv.kind == 0) {
	    fj_emit(c, FOP_INC_LINT, 1 /* pre | keep */,
		    (int16_t)lv.slot, delta, 0);
	    return VT_INT;
	}
	{
	    int vt = fj_math_load_lval(c, &lv);
	    fj_emit(c, FOP_PUSH_I, 0, 0, 0, delta);
	    fj_emit(c, FOP_ADD, 0, 0, 0, 0);
	    fj_math_store_lval(c, &lv, 1);
	    return vt;
	}
    }
    {
	int ch = fj_math_peek(m);
	if (ch == '+') { m->p++; return fj_math_unary(m); }
	if (ch == '-') {
	    int vt;
	    m->p++;
	    vt = fj_math_unary(m);
	    fj_emit(c, FOP_NEG, 0, 0, 0, 0);
	    return vt;
	}
	if (ch == '!') {
	    m->p++;
	    fj_math_unary(m);
	    fj_emit(c, FOP_LNOT, 0, 0, 0, 0);
	    return VT_INT;
	}
	if (ch == '~') {
	    m->p++;
	    fj_math_unary(m);
	    fj_emit(c, FOP_BNOT, 0, 0, 0, 0);
	    return VT_INT;
	}
    }
    return fj_math_primary(m);
}

static int
fj_math_combine_t(int a, int b)
{
    if (a == VT_NUM || b == VT_NUM) return VT_NUM;
    if (a == VT_FLT || b == VT_FLT) return VT_FLT;
    return VT_INT;
}

static int
fj_math_power(struct fj_math_p *m)
{
    int lt = fj_math_unary(m);
    if (fj_math_peek2(m, '*', '*')) {
	int rt;
	m->p += 2;
	rt = fj_math_power(m); /* right-associative */
	fj_emit(m->c, FOP_POW, 0, 0, 0, 0);
	return fj_math_combine_t(lt, rt);
    }
    return lt;
}

static int
fj_math_mul(struct fj_math_p *m)
{
    int lt = fj_math_power(m);
    for (;;) {
	int ch = fj_math_peek(m);
	if (ch == '*' && !fj_math_peek2(m, '*', '=') && !fj_math_peek2(m, '*', '*')) {
	    int rt;
	    m->p++;
	    rt = fj_math_power(m);
	    fj_emit(m->c, FOP_MUL, 0, 0, 0, 0);
	    lt = fj_math_combine_t(lt, rt);
	} else if (ch == '/' && !fj_math_peek2(m, '/', '=')) {
	    int rt;
	    m->p++;
	    rt = fj_math_power(m);
	    fj_emit(m->c, FOP_DIV, 0, 0, 0, 0);
	    lt = fj_math_combine_t(lt, rt);
	} else if (ch == '%' && !fj_math_peek2(m, '%', '=')) {
	    int rt;
	    m->p++;
	    rt = fj_math_power(m);
	    fj_emit(m->c, FOP_MOD, 0, 0, 0, 0);
	    lt = fj_math_combine_t(lt, rt);
	} else break;
    }
    return lt;
}

static int
fj_math_add(struct fj_math_p *m)
{
    int lt = fj_math_mul(m);
    for (;;) {
	int ch = fj_math_peek(m);
	if (ch == '+' && !fj_math_peek2(m, '+', '=') && !fj_math_peek2(m, '+', '+')) {
	    int rt;
	    m->p++;
	    rt = fj_math_mul(m);
	    fj_emit(m->c, FOP_ADD, 0, 0, 0, 0);
	    lt = fj_math_combine_t(lt, rt);
	} else if (ch == '-' && !fj_math_peek2(m, '-', '=') && !fj_math_peek2(m, '-', '-')) {
	    int rt;
	    m->p++;
	    rt = fj_math_mul(m);
	    fj_emit(m->c, FOP_SUB, 0, 0, 0, 0);
	    lt = fj_math_combine_t(lt, rt);
	} else break;
    }
    return lt;
}

static int
fj_math_shift(struct fj_math_p *m)
{
    int lt = fj_math_add(m);
    for (;;) {
	if (fj_math_peek2(m, '<', '<') && !fj_math_peek3(m, '<', '<', '=')) {
	    m->p += 2;
	    fj_math_add(m);
	    fj_emit(m->c, FOP_SHL, 0, 0, 0, 0);
	    lt = VT_INT;
	} else if (fj_math_peek2(m, '>', '>') && !fj_math_peek3(m, '>', '>', '=')) {
	    m->p += 2;
	    fj_math_add(m);
	    fj_emit(m->c, FOP_SHR, 0, 0, 0, 0);
	    lt = VT_INT;
	} else break;
    }
    return lt;
}

static int
fj_math_bitand(struct fj_math_p *m)
{
    int lt = fj_math_shift(m);
    while (fj_math_peek(m) == '&' && !fj_math_peek2(m, '&', '&') &&
	   !fj_math_peek2(m, '&', '=')) {
	m->p++;
	fj_math_shift(m);
	fj_emit(m->c, FOP_BAND, 0, 0, 0, 0);
	lt = VT_INT;
    }
    return lt;
}

static int
fj_math_bitxor(struct fj_math_p *m)
{
    int lt = fj_math_bitand(m);
    while (fj_math_peek(m) == '^' && !fj_math_peek2(m, '^', '^') &&
	   !fj_math_peek2(m, '^', '=')) {
	m->p++;
	fj_math_bitand(m);
	fj_emit(m->c, FOP_BXOR, 0, 0, 0, 0);
	lt = VT_INT;
    }
    return lt;
}

static int
fj_math_bitor(struct fj_math_p *m)
{
    int lt = fj_math_bitxor(m);
    while (fj_math_peek(m) == '|' && !fj_math_peek2(m, '|', '|') &&
	   !fj_math_peek2(m, '|', '=')) {
	m->p++;
	fj_math_bitxor(m);
	fj_emit(m->c, FOP_BOR, 0, 0, 0, 0);
	lt = VT_INT;
    }
    return lt;
}

static int
fj_math_rel(struct fj_math_p *m)
{
    int lt = fj_math_bitor(m);
    for (;;) {
	if (fj_math_peek2(m, '<', '=')) {
	    m->p += 2; fj_math_bitor(m);
	    fj_emit(m->c, FOP_CMP_LE, 0, 0, 0, 0); lt = VT_INT;
	} else if (fj_math_peek2(m, '>', '=')) {
	    m->p += 2; fj_math_bitor(m);
	    fj_emit(m->c, FOP_CMP_GE, 0, 0, 0, 0); lt = VT_INT;
	} else if (fj_math_peek(m) == '<' && !fj_math_peek2(m, '<', '<')) {
	    m->p++; fj_math_bitor(m);
	    fj_emit(m->c, FOP_CMP_LT, 0, 0, 0, 0); lt = VT_INT;
	} else if (fj_math_peek(m) == '>' && !fj_math_peek2(m, '>', '>')) {
	    m->p++; fj_math_bitor(m);
	    fj_emit(m->c, FOP_CMP_GT, 0, 0, 0, 0); lt = VT_INT;
	} else break;
    }
    return lt;
}

static int
fj_math_eq(struct fj_math_p *m)
{
    int lt = fj_math_rel(m);
    for (;;) {
	if (fj_math_peek2(m, '=', '=')) {
	    m->p += 2; fj_math_rel(m);
	    fj_emit(m->c, FOP_CMP_EQ, 0, 0, 0, 0); lt = VT_INT;
	} else if (fj_math_peek2(m, '!', '=')) {
	    m->p += 2; fj_math_rel(m);
	    fj_emit(m->c, FOP_CMP_NE, 0, 0, 0, 0); lt = VT_INT;
	} else break;
    }
    return lt;
}

static int
fj_math_land(struct fj_math_p *m)
{
    int lt = fj_math_eq(m);
    if (!fj_math_peek2(m, '&', '&'))
	return lt;
    {
	int false_lbl = fj_new_lbl(m->c);
	int end_lbl = fj_new_lbl(m->c);
	while (fj_math_peek2(m, '&', '&')) {
	    m->p += 2;
	    fj_emit(m->c, FOP_JZ, 0, (int16_t)false_lbl, 0, 0);
	    fj_math_eq(m);
	}
	fj_emit(m->c, FOP_TOBOOL, 0, 0, 0, 0);
	fj_emit(m->c, FOP_JMP, 0, (int16_t)end_lbl, 0, 0);
	fj_emit_lbl(m->c, false_lbl);
	fj_emit(m->c, FOP_PUSH_I, 0, 0, 0, 0);
	fj_emit_lbl(m->c, end_lbl);
	return VT_INT;
    }
}

static int
fj_math_lor(struct fj_math_p *m)
{
    int lt = fj_math_land(m);
    if (!fj_math_peek2(m, '|', '|'))
	return lt;
    {
	int true_lbl = fj_new_lbl(m->c);
	int end_lbl = fj_new_lbl(m->c);
	while (fj_math_peek2(m, '|', '|')) {
	    m->p += 2;
	    fj_emit(m->c, FOP_JNZ, 0, (int16_t)true_lbl, 0, 0);
	    fj_math_land(m);
	}
	fj_emit(m->c, FOP_TOBOOL, 0, 0, 0, 0);
	fj_emit(m->c, FOP_JMP, 0, (int16_t)end_lbl, 0, 0);
	fj_emit_lbl(m->c, true_lbl);
	fj_emit(m->c, FOP_PUSH_I, 0, 0, 0, 1);
	fj_emit_lbl(m->c, end_lbl);
	return VT_INT;
    }
}

static int
fj_math_ternary(struct fj_math_p *m)
{
    int ct = fj_math_lor(m);
    if (fj_math_peek(m) != '?')
	return ct;
    {
	int else_lbl = fj_new_lbl(m->c);
	int end_lbl = fj_new_lbl(m->c);
	int t1, t2;
	m->p++;
	fj_emit(m->c, FOP_JZ, 0, (int16_t)else_lbl, 0, 0);
	t1 = fj_math_expr(m);
	if (fj_math_peek(m) != ':') { fj_fail(m->c, "missing ':' in ternary"); return VT_NUM; }
	m->p++;
	fj_emit(m->c, FOP_JMP, 0, (int16_t)end_lbl, 0, 0);
	fj_emit_lbl(m->c, else_lbl);
	t2 = fj_math_assign(m);
	fj_emit_lbl(m->c, end_lbl);
	return (t1 == t2) ? t1 : VT_NUM;
    }
}

/* Check if current position is `<ident>[<expr>]? <assign-op>` */
static int
fj_math_assign(struct fj_math_p *m)
{
    struct fj_comp *c = m->c;
    const char *save_p;
    fj_math_skip(m);
    save_p = m->p;

    if (fj_is_ident_start((unsigned char)*m->p)) {
	const char *st = m->p;
	size_t nlen;
	const char *sub_start = NULL, *sub_end = NULL;
	int aop = 0; /* 1='=', 2='+=', 3='-=', 4='*=', 5='/=', 6='%=', 7='&=', 8='|=', 9='^=', 10='<<=', 11='>>=' */
	while (fj_is_ident_char((unsigned char)*m->p)) m->p++;
	nlen = (size_t)(m->p - st);
	fj_math_skip(m);
	if (fj_math_ch(m->p) == '[') {
	    int depth = 1;
	    m->p++;
	    sub_start = m->p;
	    while (*m->p && depth > 0) {
		char ch = fj_math_ch(m->p);
		if (ch == '[') depth++;
		else if (ch == ']') { depth--; if (depth == 0) break; }
		m->p++;
	    }
	    if (depth == 0) {
		sub_end = m->p;
		m->p++;
		fj_math_skip(m);
	    }
	}
	if (fj_math_peek(m) == '=' && !fj_math_peek2(m, '=', '=')) { aop = 1; m->p++; }
	else if (fj_math_peek2(m, '+', '=')) { aop = 2; m->p += 2; }
	else if (fj_math_peek2(m, '-', '=')) { aop = 3; m->p += 2; }
	else if (fj_math_peek2(m, '*', '=')) { aop = 4; m->p += 2; }
	else if (fj_math_peek2(m, '/', '=')) { aop = 5; m->p += 2; }
	else if (fj_math_peek2(m, '%', '=')) { aop = 6; m->p += 2; }
	else if (fj_math_peek2(m, '&', '=')) { aop = 7; m->p += 2; }
	else if (fj_math_peek2(m, '|', '=')) { aop = 8; m->p += 2; }
	else if (fj_math_peek2(m, '^', '=')) { aop = 9; m->p += 2; }
	else if (fj_math_peek3(m, '<', '<', '=')) { aop = 10; m->p += 3; }
	else if (fj_math_peek3(m, '>', '>', '=')) { aop = 11; m->p += 3; }

	if (aop > 0) {
	    struct fj_mlval lv;
	    int has_sub = (sub_start != NULL);
	    if (!fj_math_resolve_var(c, st, nlen, has_sub, &lv) || lv.kind < 0 ||
		lv.kind == 4 || lv.kind == 5) {
		fj_fail(c, "unsupported math assign lval");
		return VT_NUM;
	    }
	    if (has_sub) {
		/* Compile subscript expression onto stack */
		char sbuf[256];
		size_t slen = (size_t)(sub_end - sub_start);
		struct fj_math_p sub_m;
		if (slen >= sizeof(sbuf)) { fj_fail(c, "sub expr too long"); return VT_NUM; }
		memcpy(sbuf, sub_start, slen);
		sbuf[slen] = '\0';
		sub_m.c = c;
		sub_m.p = sbuf;
		fj_math_expr(&sub_m);
		if (aop > 1) {
		    /* Compound array assign: dup idx, load arr[idx], eval rhs, op, store */
		    fj_emit(c, FOP_DUP, 0, 0, 0, 0);
		    fj_math_load_lval(c, &lv);
		}
	    } else if (aop > 1) {
		fj_math_load_lval(c, &lv);
	    }
	    fj_math_assign(m);
	    if (aop > 1) {
		static const uint8_t op_map[] = {
		    0, 0, FOP_ADD, FOP_SUB, FOP_MUL, FOP_DIV, FOP_MOD,
		    FOP_BAND, FOP_BOR, FOP_BXOR, FOP_SHL, FOP_SHR
		};
		fj_emit(c, op_map[aop], 0, 0, 0, 0);
	    }
	    return fj_math_store_lval(c, &lv, 1);
	}
    }

    m->p = save_p;
    return fj_math_ternary(m);
}

static int
fj_math_expr(struct fj_math_p *m)
{
    int vt = fj_math_assign(m);
    while (fj_math_peek(m) == ',') {
	m->p++;
	fj_emit(m->c, FOP_POP, 0, 0, 0, 0);
	vt = fj_math_assign(m);
    }
    return vt;
}

static int
fj_compile_math_str(struct fj_comp *c, const char *str)
{
    struct fj_math_p mp;
    int vt;
    mp.c = c;
    mp.p = str;
    vt = fj_math_expr(&mp);
    fj_math_skip(&mp);
    if (*mp.p && !c->failed)
	fj_fail(c, "trailing tokens in math expr");
    return vt;
}

/* Compile a math expression and save its integer result into a new tint slot */
static int
fj_compile_math_to_tint(struct fj_comp *c, const char *str, size_t len)
{
    char buf[256];
    int tint;
    if (len >= sizeof(buf)) { fj_fail(c, "math tint expr too long"); return 0; }
    memcpy(buf, str, len);
    buf[len] = '\0';
    fj_compile_math_str(c, buf);
    tint = fj_alloc_tint(c);
    fj_emit(c, FOP_STORE_TINT, 0, (int16_t)tint, 0, 0);
    return tint;
}

/* =========================================================================
 * Word Expression Parser (fj_compile_sval)
 * ========================================================================= */

static int
fj_sval_for_var(struct fj_comp *c, const char *name, size_t nlen)
{
    int li = fj_find_local(c, name, nlen);
    if (li >= 0) {
	if (c->locals[li].kind == LK_STR)
	    return fj_intern_sval(c, SV_LSTR, 0, (int16_t)c->locals[li].slot, 0, 0);
	if (c->locals[li].kind == LK_INT)
	    return fj_intern_sval(c, SV_LINT, 0, (int16_t)c->locals[li].slot, 0, 0);
	if (c->locals[li].kind == LK_FLT)
	    return fj_intern_sval(c, SV_LFLT, 0, (int16_t)c->locals[li].slot, 0, 0);
	fj_fail(c, "bare local array as scalar sval");
	return -1;
    }
    {
	int gi = fj_intern_gpm(c, name, nlen);
	if (gi < 0) return -1;
	return fj_intern_sval(c, SV_GVAR, 0, (int16_t)gi, 0, 0);
    }
}

/* Check whether one half of an assoc subscript `a,b` is a pure integer atom
 * (digits or `$int_local`) so we can safely use the fast `"%ld,%ld"` I2 path. */
static int
fj_assoc_is_i2_atom(struct fj_comp *c, const char *s, size_t len)
{
    size_t i = 0;
    if (!len) return 0;
    if (s[0] == String || s[0] == Qstring) {
	int li;
	if (len < 2 || !fj_is_ident_start((unsigned char)s[1])) return 0;
	for (i = 2; i < len; i++)
	    if (!fj_is_ident_char((unsigned char)s[i])) return 0;
	li = fj_find_local(c, s + 1, len - 1);
	return (li >= 0 && c->locals[li].kind == LK_INT);
    }
    if (s[0] == '-' || s[0] == Dash) {
	if (len == 1) return 0;
	i = 1;
    }
    for (; i < len; i++)
	if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

static int
fj_compile_assoc_key_sval(struct fj_comp *c, const char *s, size_t len)
{
    char kbuf[128];
    size_t i;
    if (len >= sizeof(kbuf)) return -1;
    for (i = 0; i < len; i++)
	kbuf[i] = (s[i] == Comma) ? ',' : s[i];
    kbuf[len] = '\0';
    return fj_compile_sval(c, kbuf, 1);
}

/* Parse a single `${...}` expansion starting AFTER `String`/`Qstring` + `Inbrace`.
 * Updates `*pp` to point right after the matching `Outbrace`. Returns sval idx or -1. */
static int
fj_parse_braced_param(struct fj_comp *c, const char **pp)
{
    const char *p = *pp;
    const char *end;
    int depth = 1;
    /* Find matching Outbrace */
    end = p;
    while (*end && depth > 0) {
	if (*end == Meta && end[1]) { end += 2; continue; }
	if (*end == Inbrace) depth++;
	else if (*end == Outbrace) { depth--; if (depth == 0) break; }
	end++;
    }
    if (depth != 0) return -1;
    *pp = end + 1;

    /* Copy interior to NUL-terminated local buffer for clean parsing */
    {
	char ibuf[512];
	size_t ilen = (size_t)(end - p);
	const char *q;
	if (ilen >= sizeof(ibuf)) return -1;
	memcpy(ibuf, p, ilen);
	ibuf[ilen] = '\0';
	q = ibuf;

	/* 1) ${(pj:REPL:)${(@ps:SEP:)VAR}} -> SV_REPL_LIT (zjson_quote & zchat!) */
	if ((q[0] == Inpar || q[0] == '(') && q[1] == 'p' && q[2] == 'j' && q[3] == ':') {
	    const char *rstart = q + 4;
	    const char *rend = strchr(rstart, ':');
	    if (rend && (rend[1] == Outpar || rend[1] == ')') &&
		(rend[2] == String || rend[2] == Qstring) &&
		rend[3] == Inbrace &&
		(rend[4] == Inpar || rend[4] == '(') &&
		rend[5] == '@' && rend[6] == 'p' && rend[7] == 's' && rend[8] == ':') {
		const char *sstart = rend + 9;
		const char *send = strchr(sstart, ':');
		if (send && (send[1] == Outpar || send[1] == ')')) {
		    const char *vstart = send + 2;
		    const char *vend = vstart;
		    while (fj_is_ident_char((unsigned char)*vend)) vend++;
		    if (vend > vstart && *vend == Outbrace && vend[1] == '\0') {
			/* Unescape \n, \t, \r, \b, \f, \\, \" in (p) strings */
			char rdec[64], sdec[64];
			size_t rdl = 0, sdl = 0;
			int k;
			for (k = 0; k < 2; k++) {
			    const char *src = (k == 0) ? rstart : sstart;
			    const char *srce = (k == 0) ? rend : send;
			    char *dst = (k == 0) ? rdec : sdec;
			    size_t *dlen = (k == 0) ? &rdl : &sdl;
			    const char *sp = src;
			    while (sp < srce && *dlen + 2 < 64) {
				if ((*sp == Bnull || *sp == '\\') && sp + 1 < srce) {
				    char nx = sp[1];
				    if (nx == 'n') { dst[(*dlen)++] = '\n'; sp += 2; continue; }
				    if (nx == 't') { dst[(*dlen)++] = '\t'; sp += 2; continue; }
				    if (nx == 'r') { dst[(*dlen)++] = '\r'; sp += 2; continue; }
				    if (nx == 'b') { dst[(*dlen)++] = '\b'; sp += 2; continue; }
				    if (nx == 'f') { dst[(*dlen)++] = '\f'; sp += 2; continue; }
				    if (nx == '\\') { dst[(*dlen)++] = '\\'; sp += 2; continue; }
				    if (nx == '"') { dst[(*dlen)++] = '"'; sp += 2; continue; }
				    if (*sp == Bnull) { sp++; continue; }
				}
				dst[(*dlen)++] = *sp++;
			    }
			    dst[*dlen] = '\0';
			}
			{
			    int vsv = fj_sval_for_var(c, vstart, (size_t)(vend - vstart));
			    int sli = fj_intern_lit(c, sdec, sdl);
			    int rli = fj_intern_lit(c, rdec, rdl);
			    if (vsv < 0 || sli < 0 || rli < 0) return -1;
			    return fj_intern_sval(c, SV_REPL_LIT, 0,
						  (int16_t)vsv, (int16_t)sli, (int16_t)rli);
			}
		    }
		}
	    }
	    return -1;
	}

	/* 2) ${(j::)arr} or ${(j::)arr[lo,hi]} */
	if ((q[0] == Inpar || q[0] == '(') && q[1] == 'j' && q[2] == ':' &&
	    q[3] == ':' && (q[4] == Outpar || q[4] == ')')) {
	    const char *vstart = q + 5;
	    const char *vend = vstart;
	    int li, gi, is_local = 0, slot = -1;
	    while (fj_is_ident_char((unsigned char)*vend)) vend++;
	    if (vend == vstart) return -1;
	    li = fj_find_local(c, vstart, (size_t)(vend - vstart));
	    if (li >= 0) {
		if (c->locals[li].kind != LK_ARR) return -1;
		is_local = 1;
		slot = c->locals[li].slot;
	    } else {
		gi = fj_intern_gpm(c, vstart, (size_t)(vend - vstart));
		if (gi < 0) return -1;
		slot = gi;
	    }
	    if (*vend == '\0') {
		return fj_intern_sval(c, is_local ? SV_LARR_JOIN : SV_GARR_JOIN,
				      0, (int16_t)slot, 0, 0);
	    }
	    if (*vend == Inbrack || *vend == '[') {
		const char *s1 = vend + 1;
		const char *comma = NULL, *br_end = NULL;
		const char *sc = s1;
		while (*sc) {
		    if (*sc == Comma || *sc == ',') { comma = sc; }
		    else if (*sc == Outbrack || *sc == ']') { br_end = sc; break; }
		    sc++;
		}
		if (comma && br_end && br_end[1] == '\0') {
		    int tlo = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
		    int thi = fj_compile_math_to_tint(c, comma + 1, (size_t)(br_end - (comma + 1)));
		    return fj_intern_sval(c, is_local ? SV_LARR_JOIN : SV_GARR_JOIN,
					  1, (int16_t)slot, (int16_t)tlo, (int16_t)thi);
		}
	    }
	    return -1;
	}

	/* 3) ${(m)#var} or ${#var} or ${#1} */
	{
	    int is_mwidth = 0;
	    const char *r = q;
	    if ((r[0] == Inpar || r[0] == '(') && r[1] == 'm' &&
		(r[2] == Outpar || r[2] == ')')) {
		is_mwidth = 1;
		r += 3;
	    }
	    if (*r == Pound || *r == '#') {
		r++;
		if (*r >= '1' && *r <= '9' && r[1] == '\0') {
		    int asv = fj_intern_sval(c, SV_ARG, 0, (int16_t)(*r - '0'), 0, 0);
		    return fj_intern_sval(c, is_mwidth ? SV_MLEN : SV_SLEN,
					  0, (int16_t)asv, 0, 0);
		}
		if (fj_is_ident_start((unsigned char)*r)) {
		    const char *vs = r;
		    while (fj_is_ident_char((unsigned char)*r)) r++;
		    if (*r == '\0') {
			size_t nl = (size_t)(r - vs);
			int li = fj_find_local(c, vs, nl);
			if (li >= 0 && c->locals[li].kind == LK_ARR)
			    return fj_intern_sval(c, SV_LARR_LEN, 0,
						  (int16_t)c->locals[li].slot, 0, 0);
			if (li < 0 && !is_mwidth) {
			    int gi = fj_intern_gpm(c, vs, nl);
			    if (gi < 0) return -1;
			    return fj_intern_sval(c, SV_GARR_LEN, 0, (int16_t)gi, 0, 0);
			}
			{
			    int vsv = fj_sval_for_var(c, vs, nl);
			    if (vsv < 0) return -1;
			    return fj_intern_sval(c, is_mwidth ? SV_MLEN : SV_SLEN,
						  0, (int16_t)vsv, 0, 0);
			}
		    }
		}
		return -1;
	    }
	    if (is_mwidth) return -1;
	}

	/* 4) Positional arg: ${1}..${64}, ${1:-def}, ${1##[[:space:]]#} */
	if (*q >= '1' && *q <= '9') {
	    int idx1 = 0;
	    int asv;
	    while (*q >= '0' && *q <= '9') {
		idx1 = idx1 * 10 + (*q++ - '0');
		if (idx1 > 64) return -1;
	    }
	    asv = fj_intern_sval(c, SV_ARG, 0, (int16_t)idx1, 0, 0);
	    if (*q == '\0') return asv;
	    if (q[0] == ':' && (q[1] == '-' || q[1] == Dash)) {
		int dsv = fj_compile_sval(c, q + 2, 1);
		if (dsv < 0) return -1;
		return fj_intern_sval(c, SV_ARG_DEF, 0, (int16_t)idx1, (int16_t)dsv, 0);
	    }
	    if (c->cur_extglob &&
		(q[0] == Pound || q[0] == '#') && (q[1] == Pound || q[1] == '#') &&
		(q[2] == Inbrack || q[2] == '[') &&
		memcmp(q + 3, "[:space:]", 9) == 0 &&
		(q[12] == Outbrack || q[12] == ']') &&
		(q[13] == Pound || q[13] == '#') && q[14] == '\0') {
		return fj_intern_sval(c, SV_TRIM_LSPACE, 0, (int16_t)asv, 0, 0);
	    }
	    return -1;
	}

	/* 5) Named variable with optional subscript / trim / strip / default */
	if (fj_is_ident_start((unsigned char)*q)) {
	    const char *vs = q;
	    size_t nl;
	    int li, gi = -1;
	    while (fj_is_ident_char((unsigned char)*q)) q++;
	    nl = (size_t)(q - vs);
	    li = fj_find_local(c, vs, nl);

	    /* Plain ${var} */
	    if (*q == '\0')
		return fj_sval_for_var(c, vs, nl);

	    /* ${var:-} / ${var:-default} */
	    if (q[0] == ':' && (q[1] == '-' || q[1] == Dash)) {
		if (q[2] == '\0')
		    return fj_sval_for_var(c, vs, nl);
		if (li >= 0 && c->locals[li].kind == LK_ARR)
		    return -1;
		if (li < 0) {
		    int tgi = fj_intern_gpm(c, vs, nl);
		    if (tgi < 0) return -1;
		    Param cpm = psh_pm_resolve_std(c->gpm_meta[tgi].name,
						   c->gpm_meta[tgi].nlen,
						   c->gpm_meta[tgi].hv);
		    if (cpm && (PM_TYPE(cpm->node.flags) == PM_ARRAY ||
				PM_TYPE(cpm->node.flags) == PM_HASHED))
			return -1;
		}
		{
		    int vsv = fj_sval_for_var(c, vs, nl);
		    int dsv = fj_compile_sval(c, q + 2, 1);
		    if (vsv < 0 || dsv < 0) return -1;
		    return fj_intern_sval(c, SV_VAR_DEF, 0,
					  (int16_t)vsv, (int16_t)dsv, 0);
		}
	    }

	    /* ${var##[[:space:]]#} / ${var%%[[:space:]]#} (requires EXTENDED_GLOB) */
	    if (c->cur_extglob &&
		(q[0] == Pound || q[0] == '#') && (q[1] == Pound || q[1] == '#') &&
		(q[2] == Inbrack || q[2] == '[') &&
		memcmp(q + 3, "[:space:]", 9) == 0 &&
		(q[12] == Outbrack || q[12] == ']') &&
		(q[13] == Pound || q[13] == '#') && q[14] == '\0') {
		int vsv;
		if (li < 0) {
		    int tgi = fj_intern_gpm(c, vs, nl);
		    if (tgi < 0) return -1;
		    Param cpm = psh_pm_resolve_std(c->gpm_meta[tgi].name,
						   c->gpm_meta[tgi].nlen,
						   c->gpm_meta[tgi].hv);
		    if (cpm && (PM_TYPE(cpm->node.flags) == PM_ARRAY ||
				PM_TYPE(cpm->node.flags) == PM_HASHED))
			return -1;
		}
		vsv = fj_sval_for_var(c, vs, nl);
		if (vsv < 0) return -1;
		return fj_intern_sval(c, SV_TRIM_LSPACE, 0, (int16_t)vsv, 0, 0);
	    }
	    if (c->cur_extglob &&
		q[0] == '%' && q[1] == '%' &&
		(q[2] == Inbrack || q[2] == '[') &&
		memcmp(q + 3, "[:space:]", 9) == 0 &&
		(q[12] == Outbrack || q[12] == ']') &&
		(q[13] == Pound || q[13] == '#') && q[14] == '\0') {
		int vsv;
		if (li < 0) {
		    int tgi = fj_intern_gpm(c, vs, nl);
		    if (tgi < 0) return -1;
		    Param cpm = psh_pm_resolve_std(c->gpm_meta[tgi].name,
						   c->gpm_meta[tgi].nlen,
						   c->gpm_meta[tgi].hv);
		    if (cpm && (PM_TYPE(cpm->node.flags) == PM_ARRAY ||
				PM_TYPE(cpm->node.flags) == PM_HASHED))
			return -1;
		}
		vsv = fj_sval_for_var(c, vs, nl);
		if (vsv < 0) return -1;
		return fj_intern_sval(c, SV_TRIM_RSPACE, 0, (int16_t)vsv, 0, 0);
	    }

	    /* ${var%[[:space:]]*} */
	    if (q[0] == '%' && (q[1] == Inbrack || q[1] == '[') &&
		memcmp(q + 2, "[:space:]", 9) == 0 &&
		(q[11] == Outbrack || q[11] == ']') &&
		(q[12] == Star || q[12] == '*') && q[13] == '\0') {
		int vsv;
		if (li < 0) {
		    int tgi = fj_intern_gpm(c, vs, nl);
		    if (tgi < 0) return -1;
		    Param cpm = psh_pm_resolve_std(c->gpm_meta[tgi].name,
						   c->gpm_meta[tgi].nlen,
						   c->gpm_meta[tgi].hv);
		    if (cpm && (PM_TYPE(cpm->node.flags) == PM_ARRAY ||
				PM_TYPE(cpm->node.flags) == PM_HASHED))
			return -1;
		}
		vsv = fj_sval_for_var(c, vs, nl);
		if (vsv < 0) return -1;
		return fj_intern_sval(c, SV_STRIP_SUFFIX_SP, 0, (int16_t)vsv, 0, 0);
	    }

	    /* ${var#pat}, ${var##pat}, ${var%pat}, ${var%%pat}:
	     * Strictly reject glob metacharacters except explicit *lit / lit* forms! */
	    if (q[0] == '%' || q[0] == Pound || q[0] == '#') {
		int is_suf = (q[0] == '%');
		int is_long = is_suf ? (q[1] == '%') : (q[1] == Pound || q[1] == '#');
		const char *pat = q + (is_long ? 2 : 1);
		size_t plen = strlen(pat);
		char lbuf[128];
		size_t ll = 0;

		if (li < 0) {
		    int tgi = fj_intern_gpm(c, vs, nl);
		    if (tgi < 0) return -1;
		    Param cpm = psh_pm_resolve_std(c->gpm_meta[tgi].name,
						   c->gpm_meta[tgi].nlen,
						   c->gpm_meta[tgi].hv);
		    if (cpm && (PM_TYPE(cpm->node.flags) == PM_ARRAY ||
				PM_TYPE(cpm->node.flags) == PM_HASHED))
			return -1;
		}

		/* 1) Prefix wildcard + strict non-empty literal: ${v#*lit} / ${v##*lit} */
		if (!is_suf && plen >= 2 && (pat[0] == Star || pat[0] == '*')) {
		    if (fj_decode_strip_lit(pat + 1, plen - 1, lbuf, sizeof(lbuf), &ll) && ll > 0) {
			int vsv = fj_sval_for_var(c, vs, nl);
			int lidx = fj_intern_lit(c, lbuf, ll);
			if (vsv < 0 || lidx < 0) return -1;
			return fj_intern_sval(c, is_long ? SV_STRIP_PREFIX_STAR_LIT_LONG
							 : SV_STRIP_PREFIX_STAR_LIT,
					      0, (int16_t)vsv, (int16_t)lidx, 0);
		    }
		    return -1;
		}
		/* 2) Strict non-empty literal + suffix wildcard: ${v%lit*} / ${v%%lit*} */
		if (is_suf && plen >= 2 && (pat[plen - 1] == Star || pat[plen - 1] == '*')) {
		    if (fj_decode_strip_lit(pat, plen - 1, lbuf, sizeof(lbuf), &ll) && ll > 0) {
			int vsv = fj_sval_for_var(c, vs, nl);
			int lidx = fj_intern_lit(c, lbuf, ll);
			if (vsv < 0 || lidx < 0) return -1;
			return fj_intern_sval(c, is_long ? SV_STRIP_SUFFIX_LIT_STAR_LONG
							 : SV_STRIP_SUFFIX_LIT_STAR,
					      0, (int16_t)vsv, (int16_t)lidx, 0);
		    }
		    return -1;
		}
		/* 3) Pure literal (ZERO glob/quote metacharacters): ${v#lit} / ${v%lit} */
		if (fj_decode_strip_lit(pat, plen, lbuf, sizeof(lbuf), &ll)) {
		    int vsv = fj_sval_for_var(c, vs, nl);
		    int lidx = fj_intern_lit(c, lbuf, ll);
		    if (vsv < 0 || lidx < 0) return -1;
		    return fj_intern_sval(c, is_suf ? SV_STRIP_SUFFIX_LIT : SV_STRIP_PREFIX_LIT,
					  0, (int16_t)vsv, (int16_t)lidx, 0);
		}
		return -1;
	    }

	    /* Subscript: ${var[...]} or ${map[$x,$y]-} */
	    if (*q == Inbrack || *q == '[') {
		const char *s1 = q + 1;
		const char *br_end = NULL;
		const char *comma = NULL;
		const char *sc = s1;
		int depth_b = 1;
		while (*sc && depth_b > 0) {
		    if (*sc == Inbrack || *sc == '[') depth_b++;
		    else if (*sc == Outbrack || *sc == ']') {
			depth_b--;
			if (depth_b == 0) { br_end = sc; break; }
		    } else if (depth_b == 1 && (*sc == Comma || *sc == ',')) {
			comma = sc;
		    }
		    sc++;
		}
		if (!br_end) return -1;
		/* Trailing '-' or ':-def' allowed for assoc default ${map[$x,$y]-} / ${map[k]:-0} */
		int has_dash = (br_end[1] == '-' || br_end[1] == Dash) && br_end[2] == '\0';
		int has_col_dash = (br_end[1] == ':' && (br_end[2] == '-' || br_end[2] == Dash));
		if (br_end[1] != '\0' && !has_dash && !has_col_dash) return -1;

		/* Distinguish local array, global array, global assoc, or scalar slice/index! */
		if (li >= 0 && c->locals[li].kind == LK_ARR) {
		    if (comma || has_dash || has_col_dash) return -1;
		    int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
		    return fj_intern_sval(c, SV_LARR_ELEM, 0,
					  (int16_t)c->locals[li].slot, (int16_t)ti, 0);
		}
		if (li < 0) {
		    gi = fj_intern_gpm(c, vs, nl);
		    if (gi < 0) return -1;
		    Param cur_pm = psh_pm_resolve_std(c->gpm_meta[gi].name,
						      c->gpm_meta[gi].nlen,
						      c->gpm_meta[gi].hv);
		    if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_HASHED) {
			c->gpm_meta[gi].is_assoc = 1;
			if (comma && !has_col_dash &&
			    fj_assoc_is_i2_atom(c, s1, (size_t)(comma - s1)) &&
			    fj_assoc_is_i2_atom(c, comma + 1, (size_t)(br_end - (comma + 1)))) {
			    int tx = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
			    int ty = fj_compile_math_to_tint(c, comma + 1,
							     (size_t)(br_end - (comma + 1)));
			    return fj_intern_sval(c, SV_ASSOC_GET_I2, 0,
						  (int16_t)gi, (int16_t)tx, (int16_t)ty);
			} else {
			    int dsv = 0;
			    int ksv = fj_compile_assoc_key_sval(c, s1, (size_t)(br_end - s1));
			    if (ksv < 0) return -1;
			    if (has_col_dash) {
				dsv = fj_compile_sval(c, br_end + 3, 1);
				if (dsv < 0) return -1;
			    }
			    return fj_intern_sval(c, SV_ASSOC_GET_S,
						  (uint8_t)(has_col_dash ? 1 : 0),
						  (int16_t)gi, (int16_t)ksv, (int16_t)dsv);
			}
		    }
		    if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_ARRAY) {
			/* Check reverse-search subscript: ${arr[(ib:expr:)pattern]} */
			if (!has_dash && !has_col_dash &&
			    (s1[0] == Inpar || s1[0] == '(') &&
			    s1[1] == 'i' && s1[2] == 'b' && s1[3] == ':') {
			    const char *est = s1 + 4;
			    const char *eend = est;
			    while (eend < br_end && *eend != ':') eend++;
			    if (eend < br_end && (eend[1] == Outpar || eend[1] == ')')) {
				const char *pat_s = eend + 2;
				size_t pat_l = (size_t)(br_end - pat_s);
				char pbuf[256];
				size_t pn = 0;
				const char *ps = pat_s;
				int pok = 1;
				/* Expand any ${const_local} inside the character class (e.g. [^${whitespace}]) */
				while (ps < pat_s + pat_l && pok) {
				    if ((*ps == String || *ps == Qstring) && ps + 1 < pat_s + pat_l &&
					ps[1] == Inbrace) {
					const char *vs = ps + 2, *ve = vs;
					while (ve < pat_s + pat_l && *ve != Outbrace) ve++;
					if (ve < pat_s + pat_l && *ve == Outbrace) {
					    int vli = fj_find_local(c, vs, (size_t)(ve - vs));
					    if (vli >= 0 && c->locals[vli].kind == LK_STR) {
						int16_t cl = c->str_const_lit[c->locals[vli].slot];
						if (cl >= 0 && pn + c->lit_lens[cl] < sizeof(pbuf) - 1) {
						    memcpy(pbuf + pn, c->lit_strs[cl], c->lit_lens[cl]);
						    pn += c->lit_lens[cl];
						    ps = ve + 1;
						    continue;
						}
					    }
					}
					pok = 0;
					break;
				    }
				    if (pn + 1 >= sizeof(pbuf)) { pok = 0; break; }
				    pbuf[pn++] = *ps++;
				}
				pbuf[pn] = '\0';
				if (pok) {
				    struct fj_bmap bm;
				    if (fj_parse_pattern(c, pbuf, &bm) &&
					bm.kind == BM_SINGLE_CLASS) {
					int ts = fj_compile_math_to_tint(c, est, (size_t)(eend - est));
					int bmi = fj_intern_bmap(c, &bm);
					if (bmi >= 0)
					    return fj_intern_sval(c, SV_GARR_REVSEARCH_BM, 0,
								  (int16_t)gi, (int16_t)ts, (int16_t)bmi);
				    }
				}
			    }
			    return -1;
			}
			if (comma || has_dash || has_col_dash) return -1;
			int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
			return fj_intern_sval(c, SV_GARR_ELEM, 0,
					      (int16_t)gi, (int16_t)ti, 0);
		    }
		}
		/* Scalar index or slice! */
		if (has_dash || has_col_dash) return -1;
		{
		    int bsv = fj_sval_for_var(c, vs, nl);
		    if (bsv < 0) return -1;
		    if (comma) {
			int tlo = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
			int thi = fj_compile_math_to_tint(c, comma + 1,
							 (size_t)(br_end - (comma + 1)));
			return fj_intern_sval(c, SV_STR_SLICE, 0,
					      (int16_t)bsv, (int16_t)tlo, (int16_t)thi);
		    } else {
			int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
			return fj_intern_sval(c, SV_STR_INDEX, 0,
					      (int16_t)bsv, (int16_t)ti, 0);
		    }
		}
	    }
	}
    }
    return -1;
}

/* Compile any Zsh word (single expansion, literal, or multi-part template) into sval idx. */
static int
fj_compile_sval(struct fj_comp *c, const char *raw, int htok)
{
    if (c->failed) return -1;
    if (!htok) {
	int li = fj_intern_lit(c, raw, strlen(raw));
	if (li < 0) return -1;
	return fj_intern_sval(c, SV_LIT, 0, (int16_t)li, 0, 0);
    }

    /* Fast check: pure literal with quotes/backslashes only? */
    {
	char lbuf[512];
	size_t ll = 0;
	if (fj_decode_literal(raw, lbuf, sizeof(lbuf), &ll)) {
	    int li = fj_intern_lit(c, lbuf, ll);
	    if (li < 0) return -1;
	    return fj_intern_sval(c, SV_LIT, 0, (int16_t)li, 0, 0);
	}
    }

    /* General word scanner: collects 1..FJ_MAX_TMPL_PARTS svals */
    {
	int16_t parts[FJ_MAX_TMPL_PARTS];
	int nparts = 0;
	char lit_run[512];
	size_t lit_n = 0;
	const char *p = raw;

	while (*p) {
	    unsigned char uc = (unsigned char)*p;
	    if (uc == (unsigned char)Dnull || uc == (unsigned char)Snull ||
		uc == (unsigned char)Nularg) {
		p++;
		continue;
	    }
	    if (uc == (unsigned char)Bnull) {
		p++;
		if (!*p) break;
		if (*p == Meta && p[1]) {
		    if (lit_n + 2 >= sizeof(lit_run)) return -1;
		    lit_run[lit_n++] = *p++;
		    lit_run[lit_n++] = *p++;
		} else {
		    if (lit_n + 1 >= sizeof(lit_run)) return -1;
		    lit_run[lit_n++] = *p++;
		}
		continue;
	    }
	    if (uc == (unsigned char)Meta && p[1]) {
		if (lit_n + 2 >= sizeof(lit_run)) return -1;
		lit_run[lit_n++] = *p++;
		lit_run[lit_n++] = *p++;
		continue;
	    }
	    if (uc == (unsigned char)Dash) {
		if (lit_n + 1 >= sizeof(lit_run)) return -1;
		lit_run[lit_n++] = '-';
		p++;
		continue;
	    }
	    if (uc == (unsigned char)String && p[1] == Snull) {
		if (!fj_expand_dollar_quote(&p, lit_run, sizeof(lit_run), &lit_n))
		    return -1;
		continue;
	    }
	    if (uc == (unsigned char)String || uc == (unsigned char)Qstring) {
		int part_sv = -1;
		/* Flush accumulated literal run */
		if (lit_n > 0) {
		    int li = fj_intern_lit(c, lit_run, lit_n);
		    if (li < 0 || nparts >= FJ_MAX_TMPL_PARTS) return -1;
		    parts[nparts++] = (int16_t)fj_intern_sval(c, SV_LIT, 0, (int16_t)li, 0, 0);
		    lit_n = 0;
		}
		p++;
		if (*p == Inparmath) {
		    /* $(( expr )) */
		    const char *mstart = p + 1;
		    const char *mend = mstart;
		    int depth = 1;
		    while (*mend && depth > 0) {
			if (*mend == Inparmath) depth++;
			else if (*mend == Outparmath) { depth--; if (depth == 0) break; }
			mend++;
		    }
		    if (depth != 0) return -1;
		    {
			char mbuf[256];
			size_t ml = (size_t)(mend - mstart);
			int vt;
			if (ml >= sizeof(mbuf)) return -1;
			memcpy(mbuf, mstart, ml);
			mbuf[ml] = '\0';
			vt = fj_compile_math_str(c, mbuf);
			if (c->failed) return -1;
			if (vt == VT_INT) {
			    int ti = fj_alloc_tint(c);
			    fj_emit(c, FOP_STORE_TINT, 0, (int16_t)ti, 0, 0);
			    part_sv = fj_intern_sval(c, SV_TINT, 0, (int16_t)ti, 0, 0);
			} else if (vt == VT_FLT) {
			    int tf = fj_alloc_tflt(c);
			    fj_emit(c, FOP_STORE_TFLT, 0, (int16_t)tf, 0, 0);
			    part_sv = fj_intern_sval(c, SV_TFLT, 0, (int16_t)tf, 0, 0);
			} else {
			    int tn = fj_alloc_tnum(c);
			    fj_emit(c, FOP_STORE_TNUM, 0, (int16_t)tn, 0, 0);
			    part_sv = fj_intern_sval(c, SV_TNUM, 0, (int16_t)tn, 0, 0);
			}
			p = mend + 1;
		    }
		} else if (*p == Inbrace) {
		    p++;
		    part_sv = fj_parse_braced_param(c, &p);
		} else if (*p == Pound || *p == '#') {
		    p++;
		    if (fj_is_ident_start((unsigned char)*p)) {
			const char *vs = p;
			size_t nl;
			int li;
			while (fj_is_ident_char((unsigned char)*p)) p++;
			nl = (size_t)(p - vs);
			if (*p == Inbrack || *p == '[') return -1;
			li = fj_find_local(c, vs, nl);
			if (li >= 0 && c->locals[li].kind == LK_ARR) {
			    part_sv = fj_intern_sval(c, SV_LARR_LEN, 0,
						     (int16_t)c->locals[li].slot, 0, 0);
			} else if (li < 0) {
			    int gi = fj_intern_gpm(c, vs, nl);
			    if (gi < 0) return -1;
			    part_sv = fj_intern_sval(c, SV_GARR_LEN, 0, (int16_t)gi, 0, 0);
			} else {
			    int vsv = fj_sval_for_var(c, vs, nl);
			    if (vsv < 0) return -1;
			    part_sv = fj_intern_sval(c, SV_SLEN, 0, (int16_t)vsv, 0, 0);
			}
		    } else if ((*p >= '0' && *p <= '9') || *p == '@' || *p == '*' ||
			       *p == '?' || *p == '#' || *p == '$' || *p == '!' ||
			       *p == Star || *p == Quest || *p == Pound || *p == Bang) {
			return -1;
		    } else {
			part_sv = fj_intern_sval(c, SV_ARGC, 0, 0, 0, 0);
		    }
		} else if (*p >= '1' && *p <= '9') {
		    int idx1 = 0;
		    while (*p >= '0' && *p <= '9') {
			idx1 = idx1 * 10 + (*p++ - '0');
			if (idx1 > 64) return -1;
		    }
		    if (*p == Inbrack || *p == '[') return -1;
		    part_sv = fj_intern_sval(c, SV_ARG, 0, (int16_t)idx1, 0, 0);
		} else if (fj_is_ident_start((unsigned char)*p)) {
		    const char *vs = p;
		    size_t nl;
		    while (fj_is_ident_char((unsigned char)*p)) p++;
		    nl = (size_t)(p - vs);
		    /* Optional unbraced subscript: $batch[i+2], $enemy_x[$i], $text[i] */
		    if (*p == Inbrack || *p == '[') {
			const char *s1 = p + 1;
			const char *br_end = NULL;
			const char *comma = NULL;
			const char *sc = s1;
			int depth_b = 1;
			while (*sc && depth_b > 0) {
			    if (*sc == Inbrack || *sc == '[') depth_b++;
			    else if (*sc == Outbrack || *sc == ']') {
				depth_b--;
				if (depth_b == 0) { br_end = sc; break; }
			    } else if (depth_b == 1 && (*sc == Comma || *sc == ',')) {
				comma = sc;
			    }
			    sc++;
			}
			if (!br_end) return -1;
			p = br_end + 1;
			{
			    int li = fj_find_local(c, vs, nl);
			    if (li >= 0 && c->locals[li].kind == LK_ARR) {
				if (comma) return -1;
				int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
				part_sv = fj_intern_sval(c, SV_LARR_ELEM, 0,
							 (int16_t)c->locals[li].slot,
							 (int16_t)ti, 0);
			    } else if (li < 0) {
				int gi = fj_intern_gpm(c, vs, nl);
				if (gi < 0) return -1;
				Param cur_pm = psh_pm_resolve_std(c->gpm_meta[gi].name,
								  c->gpm_meta[gi].nlen,
								  c->gpm_meta[gi].hv);
				if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_ARRAY) {
				    if (comma) return -1;
				    int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
				    part_sv = fj_intern_sval(c, SV_GARR_ELEM, 0,
							     (int16_t)gi, (int16_t)ti, 0);
				} else if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_HASHED) {
				    c->gpm_meta[gi].is_assoc = 1;
				    if (comma &&
					fj_assoc_is_i2_atom(c, s1, (size_t)(comma - s1)) &&
					fj_assoc_is_i2_atom(c, comma + 1, (size_t)(br_end - (comma + 1)))) {
					int tx = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
					int ty = fj_compile_math_to_tint(c, comma + 1,
									 (size_t)(br_end - (comma + 1)));
					part_sv = fj_intern_sval(c, SV_ASSOC_GET_I2, 0,
								 (int16_t)gi, (int16_t)tx, (int16_t)ty);
				    } else {
					int ksv = fj_compile_assoc_key_sval(c, s1, (size_t)(br_end - s1));
					if (ksv < 0) return -1;
					part_sv = fj_intern_sval(c, SV_ASSOC_GET_S, 0,
								 (int16_t)gi, (int16_t)ksv, 0);
				    }
				} else {
				    int bsv = fj_sval_for_var(c, vs, nl);
				    if (comma) {
					int tlo = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
					int thi = fj_compile_math_to_tint(c, comma + 1,
									  (size_t)(br_end - (comma + 1)));
					part_sv = fj_intern_sval(c, SV_STR_SLICE, 0,
								 (int16_t)bsv, (int16_t)tlo, (int16_t)thi);
				    } else {
					int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
					part_sv = fj_intern_sval(c, SV_STR_INDEX, 0,
								 (int16_t)bsv, (int16_t)ti, 0);
				    }
				}
			    } else {
				int bsv = fj_sval_for_var(c, vs, nl);
				if (comma) {
				    int tlo = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
				    int thi = fj_compile_math_to_tint(c, comma + 1,
								      (size_t)(br_end - (comma + 1)));
				    part_sv = fj_intern_sval(c, SV_STR_SLICE, 0,
							     (int16_t)bsv, (int16_t)tlo, (int16_t)thi);
				} else {
				    int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
				    part_sv = fj_intern_sval(c, SV_STR_INDEX, 0,
							     (int16_t)bsv, (int16_t)ti, 0);
				}
			    }
			}
		    } else {
			part_sv = fj_sval_for_var(c, vs, nl);
		    }
		} else {
		    return -1;
		}
		if (part_sv < 0 || c->failed || nparts >= FJ_MAX_TMPL_PARTS)
		    return -1;
		parts[nparts++] = (int16_t)part_sv;
		continue;
	    }
	    if (itok(uc))
		return -1; /* glob/command-subst/process-subst in word */
	    if (lit_n + 1 >= sizeof(lit_run)) return -1;
	    lit_run[lit_n++] = (char)uc;
	    p++;
	}

	if (lit_n > 0) {
	    int li = fj_intern_lit(c, lit_run, lit_n);
	    if (li < 0 || nparts >= FJ_MAX_TMPL_PARTS) return -1;
	    parts[nparts++] = (int16_t)fj_intern_sval(c, SV_LIT, 0, (int16_t)li, 0, 0);
	}
	if (nparts == 0) {
	    int li = fj_intern_lit(c, "", 0);
	    return fj_intern_sval(c, SV_LIT, 0, (int16_t)li, 0, 0);
	}
	if (nparts == 1)
	    return parts[0];
	if (c->ntmpls >= FJ_MAX_TMPLS) { fj_fail(c, "too many tmpls"); return -1; }
	{
	    int tidx = c->ntmpls++;
	    int k;
	    c->tmpls[tidx].nparts = nparts;
	    for (k = 0; k < nparts; k++)
		c->tmpls[tidx].parts[k] = parts[k];
	    return fj_intern_sval(c, SV_TMPL, 0, (int16_t)tidx, 0, 0);
	}
    }
}

/* =========================================================================
 * Super-IR Frontend: Statements, Control Flow, Conditions, Cold Bridges
 * ========================================================================= */

static void fj_compile_list(struct fj_comp *c, Wordcode *pc_p, Wordcode limit, int allow_tail_cold);

/* Helper: advance past one WC_LIST item cleanly */
static Wordcode
fj_next_list_item(Wordcode pc)
{
    wordcode lc = *pc++;
    if (WC_LIST_TYPE(lc) & Z_SIMPLE)
	return pc + WC_LIST_SKIP(lc);
    while (wc_code(*pc) == WC_SUBLIST) {
	wordcode sc = *pc++;
	pc += WC_SUBLIST_SKIP(sc);
	if (WC_SUBLIST_TYPE(sc) == WC_SUBLIST_END)
	    break;
    }
    return pc;
}

/* Record identifiers referenced in a tokenized word (or math expr) into c->ref_globals. */
static void
fj_scan_math_str_refs(struct fj_comp *c, const char *s, size_t len)
{
    const char *p = s, *end = s + len;
    while (p < end) {
	unsigned char ch = (unsigned char)*p;
	if (ch == (unsigned char)Meta && p + 1 < end) { p += 2; continue; }
	if (fj_is_ident_start(ch)) {
	    const char *id = p;
	    size_t idl;
	    p++;
	    while (p < end && fj_is_ident_char((unsigned char)*p)) p++;
	    idl = (size_t)(p - id);
	    if (fj_find_local(c, id, idl) < 0)
		fj_add_ref_global(c, id, idl);
	    continue;
	}
	p++;
    }
}

static void
fj_scan_word_refs(struct fj_comp *c, const char *raw, int htok, int is_math)
{
    const char *p;
    if (!raw || !*raw)
	return;
    if (is_math) {
	fj_scan_math_str_refs(c, raw, strlen(raw));
	return;
    }
    if (!htok)
	return;
    p = raw;
    while (*p) {
	unsigned char ch = (unsigned char)*p;
	if (ch == (unsigned char)Meta && p[1]) { p += 2; continue; }
	if (ch == (unsigned char)String || ch == (unsigned char)Qstring) {
	    p++;
	    if (*p == Inbrace) {
		int depth = 1;
		p++;
		/* Skip parameter expansion flags ${(flags)...}, checking for (P) */
		if (*p == Inpar || *p == '(') {
		    p++;
		    while (*p && *p != Outpar && *p != ')') {
			if (*p == 'P') c->fn->reads_unknown_globals = 1;
			p++;
		    }
		    if (*p) p++;
		}
		while (*p == '#' || *p == '+' || *p == '~' || *p == '=' || *p == '^' ||
		       *p == Tilde || *p == Pound || *p == Hat || *p == Equals)
		    p++;
		if (fj_is_ident_start((unsigned char)*p)) {
		    const char *id = p;
		    size_t idl;
		    p++;
		    while (fj_is_ident_char((unsigned char)*p)) p++;
		    idl = (size_t)(p - id);
		    if (fj_find_local(c, id, idl) < 0)
			fj_add_ref_global(c, id, idl);
		}
		/* Scan inside remaining ${...} for subscripts [math] or nested $var */
		while (*p && depth > 0) {
		    unsigned char ic = (unsigned char)*p;
		    if (ic == (unsigned char)Meta && p[1]) { p += 2; continue; }
		    if (ic == (unsigned char)Inbrace) { depth++; p++; continue; }
		    if (ic == (unsigned char)Outbrace) { depth--; p++; continue; }
		    if (ic == (unsigned char)Inbrack || ic == '[') {
			const char *bs = ++p;
			int bd = 1;
			while (*p && bd > 0) {
			    if (*p == Inbrack || *p == '[') bd++;
			    else if (*p == Outbrack || *p == ']') bd--;
			    if (bd > 0) p++;
			}
			fj_scan_math_str_refs(c, bs, (size_t)(p - bs));
			if (*p) p++;
			continue;
		    }
		    if (ic == (unsigned char)String || ic == (unsigned char)Qstring) {
			/* Let outer loop rescan nested expansion */
			break;
		    }
		    p++;
		}
		continue;
	    }
	    if (*p == Inparmath) {
		/* $(( math )) stored as String Inparmath ... Outparmath */
		const char *ms = ++p;
		int md = 1;
		while (*p && md > 0) {
		    if (*p == Meta && p[1]) { p += 2; continue; }
		    if (*p == Inparmath) md++;
		    else if (*p == Outparmath) md--;
		    if (md > 0) p++;
		}
		fj_scan_math_str_refs(c, ms, (size_t)(p - ms));
		if (*p == Outparmath) p++;
		continue;
	    }
	    if (*p == Inpar && p[1] == Inpar) {
		/* $(( math )) */
		const char *ms = p + 2;
		int pd = 2;
		p += 2;
		while (*p && pd > 0) {
		    if (*p == Inpar || *p == '(') pd++;
		    else if (*p == Outpar || *p == ')') pd--;
		    if (pd > 0) p++;
		}
		fj_scan_math_str_refs(c, ms, (size_t)(p - ms));
		if (*p) p++;
		continue;
	    }
	    if (*p == Inpar) {
		/* $( cmd ) -> scan inner text conservatively */
		c->fn->reads_unknown_globals = 1;
		p++;
		continue;
	    }
	    if (*p == Pound || *p == '#')
		p++;
	    if (fj_is_ident_start((unsigned char)*p)) {
		const char *id = p;
		size_t idl;
		p++;
		while (fj_is_ident_char((unsigned char)*p)) p++;
		idl = (size_t)(p - id);
		if (fj_find_local(c, id, idl) < 0)
		    fj_add_ref_global(c, id, idl);
		if (*p == Inbrack || *p == '[') {
		    const char *bs = ++p;
		    int bd = 1;
		    while (*p && bd > 0) {
			if (*p == Inbrack || *p == '[') bd++;
			else if (*p == Outbrack || *p == ']') bd--;
			if (bd > 0) p++;
		    }
		    fj_scan_math_str_refs(c, bs, (size_t)(p - bs));
		    if (*p) p++;
		}
		continue;
	    }
	    continue;
	}
	if (ch == (unsigned char)Inang || ch == (unsigned char)OutangProc ||
	    ch == (unsigned char)Tick || ch == (unsigned char)Qtick) {
	    c->fn->reads_unknown_globals = 1;
	}
	p++;
    }
}

struct fj_cold_scan_ctx {
    int is_func_tail;
    int track_locals;
    int declares_local;
    int mutates_pparams;
    int unsafe_cold;
    int decl_error;
    int depth;
    Shfunc called_shfs[32];
    int ncalled_shfs;
};

static void
fj_scan_add_local_shadow(struct fj_comp *c, const char *nam)
{
    size_t nl = strlen(nam);
    if (!nl || fj_find_local(c, nam, nl) >= 0)
	return;
    if (c->nlocals >= FJ_MAX_LOCALS)
	return;
    c->locals[c->nlocals].name = strdup(nam);
    c->locals[c->nlocals].nlen = nl;
    c->locals[c->nlocals].hv = fj_hash_str(nam, nl);
    c->nlocals++;
}

static void fj_walk_cold_list(struct fj_comp *c, Wordcode start, Wordcode end,
			      struct fj_cold_scan_ctx *ctx);

static void
fj_record_cold_decl_name(struct fj_comp *c, struct fj_cold_scan_ctx *ctx, const char *nam)
{
    if (ctx->is_func_tail)
	return;
    if (c->ncold_decl_names >= 16) {
	ctx->decl_error = 1;
	return;
    }
    c->cold_decl_site[c->ncold_decl_names] = c->ncoldsites;
    c->cold_decl_names[c->ncold_decl_names++] = strdup(nam);
}

static void
fj_record_lhs_var(struct fj_comp *c, const char *lhs)
{
    const char *p = lhs;
    if (!lhs || !fj_is_ident_start((unsigned char)*p))
	return;
    while (fj_is_ident_char((unsigned char)*p)) p++;
    if (fj_find_local(c, lhs, (size_t)(p - lhs)) < 0)
	fj_add_ref_global(c, lhs, (size_t)(p - lhs));
    if (*p == Inbrack || *p == '[')
	fj_scan_math_str_refs(c, p + 1, strlen(p + 1));
}

static void
fj_scan_wc_word(struct fj_comp *c, wordcode wc, int is_math)
{
    char sb[4];
    int tok = 0;
    const char *raw = fj_wc_rawstr(c->eprog, wc, sb, &tok);
    fj_scan_word_refs(c, raw, tok, is_math);
}

static void
fj_walk_cold_cond(struct fj_comp *c, Wordcode *p_ptr, Wordcode lim, int depth)
{
    wordcode cc;
    int ctype;
    if (depth > 16 || *p_ptr >= lim)
	return;
    cc = *(*p_ptr)++;
    if (wc_code(cc) != WC_COND) { (*p_ptr)--; return; }
    ctype = WC_COND_TYPE(cc);
    if (ctype == COND_NOT) {
	fj_walk_cold_cond(c, p_ptr, lim, depth + 1);
    } else if (ctype == COND_AND || ctype == COND_OR) {
	fj_walk_cold_cond(c, p_ptr, lim, depth + 1);
	fj_walk_cold_cond(c, p_ptr, lim, depth + 1);
    } else if (ctype == COND_STREQ || ctype == COND_STRDEQ || ctype == COND_STRNEQ) {
	if (*p_ptr + 3 <= lim) {
	    char pb[4];
	    int ptok = 0;
	    const char *praw = fj_wc_rawstr(c->eprog, (*p_ptr)[1], pb, &ptok);
	    fj_scan_wc_word(c, (*p_ptr)[0], 0);
	    fj_scan_wc_word(c, (*p_ptr)[1], 0);
	    if (ptok && (strchr(praw, Pound) || strchr(praw, '#')))
		c->fn->cold_writes_unknown = 1;
	    *p_ptr += 3;
	}
    } else if (ctype == COND_EQ || ctype == COND_NE || ctype == COND_LT ||
	       ctype == COND_LE || ctype == COND_GT || ctype == COND_GE) {
	if (*p_ptr + 2 <= lim) {
	    fj_scan_wc_word(c, (*p_ptr)[0], 1);
	    fj_scan_wc_word(c, (*p_ptr)[1], 1);
	    *p_ptr += 2;
	}
    } else if (ctype >= COND_NT && ctype <= COND_STRLT) {
	if (*p_ptr + 2 <= lim) {
	    fj_scan_wc_word(c, (*p_ptr)[0], 0);
	    fj_scan_wc_word(c, (*p_ptr)[1], 0);
	    *p_ptr += 2;
	}
    } else if (ctype == COND_REGEX) {
	if (*p_ptr + 2 <= lim) {
	    fj_scan_wc_word(c, (*p_ptr)[0], 0);
	    fj_scan_wc_word(c, (*p_ptr)[1], 0);
	    *p_ptr += 2;
	}
	c->fn->cold_writes_unknown = 1;
    } else if (ctype == COND_MOD || ctype == COND_MODI) {
	int n = (ctype == COND_MOD) ? (int)WC_COND_SKIP(cc) : 2;
	int k;
	if (*p_ptr < lim) (*p_ptr)++; /* mod/op name */
	for (k = 0; k < n && *p_ptr < lim; k++)
	    fj_scan_wc_word(c, *(*p_ptr)++, 0);
	c->fn->cold_writes_unknown = 1;
    } else {
	/* Unary file/string/option test */
	if (*p_ptr < lim)
	    fj_scan_wc_word(c, *(*p_ptr)++, 0);
    }
}

static void
fj_walk_cold_cmd(struct fj_comp *c, Wordcode p, Wordcode lim,
		 struct fj_cold_scan_ctx *ctx)
{
    char sb[4];
    int tok = 0;
    if (ctx->depth > 16) { c->fn->reads_unknown_globals = 1; return; }
    ctx->depth++;

    /* Leading redirects & pre-command assignments */
    while (p < lim) {
	unsigned ct = wc_code(*p);
	if (ct == WC_REDIR) {
	    wordcode rc = *p;
	    int rw = WC_REDIR_WORDS(rc);
	    if (p + rw > lim) { ctx->depth--; return; }
	    fj_scan_wc_word(c, p[2], 0);
	    if (WC_REDIR_VARID(rc)) {
		const char *vn = fj_wc_rawstr(c->eprog, p[3], sb, &tok);
		if (!tok) fj_record_lhs_var(c, vn);
	    }
	    p += rw;
	    continue;
	}
	if (ct == WC_ASSIGN) {
	    wordcode ac = *p++;
	    int is_arr = (WC_ASSIGN_TYPE(ac) == WC_ASSIGN_ARRAY);
	    if (p >= lim) break;
	    fj_record_lhs_var(c, fj_wc_rawstr(c->eprog, *p++, sb, &tok));
	    if (is_arr) {
		int k, ne = (int)WC_ASSIGN_NUM(ac);
		for (k = 0; k < ne && p < lim; k++)
		    fj_scan_wc_word(c, *p++, 0);
	    } else if (p < lim) {
		fj_scan_wc_word(c, *p++, 0);
	    }
	    continue;
	}
	break;
    }

    if (p >= lim) { ctx->depth--; return; }

    switch (wc_code(*p)) {
    case WC_SIMPLE: {
	int argc = (int)WC_SIMPLE_ARGC(*p++);
	int k;
	if (argc > 0 && p < lim) {
	    const char *cmd = fj_wc_rawstr(c->eprog, p[0], sb, &tok);
	    int scan_bare_vars = 0;
	    if (!tok) {
		if (strcmp(cmd, "shift") == 0 || strcmp(cmd, "set") == 0)
		    ctx->mutates_pparams = 1;
		else if (strcmp(cmd, "trap") == 0 || strcmp(cmd, "getopts") == 0 ||
			 strcmp(cmd, "disable") == 0 || strcmp(cmd, "enable") == 0 ||
			 strcmp(cmd, "zmodload") == 0)
		    ctx->unsafe_cold = 1;
		else if (!ctx->is_func_tail &&
			 (strcmp(cmd, "setopt") == 0 || strcmp(cmd, "unsetopt") == 0 ||
			  strcmp(cmd, "emulate") == 0))
		    ctx->unsafe_cold = 1;
		else if (strcmp(cmd, "eval") == 0 || strcmp(cmd, "source") == 0 ||
			 strcmp(cmd, ".") == 0 || strcmp(cmd, "builtin") == 0 ||
			 strcmp(cmd, "command") == 0 || strcmp(cmd, "noglob") == 0 ||
			 strcmp(cmd, "nocorrect") == 0)
		    c->fn->reads_unknown_globals = 1;
		else if (strcmp(cmd, "read") == 0 || strcmp(cmd, "vared") == 0 ||
			 strcmp(cmd, "unset") == 0 || strcmp(cmd, "printf") == 0) {
		    scan_bare_vars = 1;
		    if (strcmp(cmd, "read") == 0) {
			fj_add_ref_global(c, "REPLY", 5);
			fj_add_ref_global(c, "reply", 5);
		    }
		} else if (builtintab->getnode(builtintab, (char *)cmd)) {
		    /* Pure core builtins never read/write arbitrary caller-local var names;
		     * any other/module builtin (zdraw, zparseopts, zstyle, zstat, ...) might! */
		    if (strcmp(cmd, "print") == 0)
			c->fn->cold_writes_unknown = 1; /* print -v var writes globals */
		    if (strcmp(cmd, "true") != 0 && strcmp(cmd, "false") != 0 &&
			strcmp(cmd, ":") != 0 && strcmp(cmd, "echo") != 0 &&
			strcmp(cmd, "print") != 0 && strcmp(cmd, "return") != 0 &&
			strcmp(cmd, "break") != 0 && strcmp(cmd, "continue") != 0 &&
			strcmp(cmd, "test") != 0 && strcmp(cmd, "[") != 0 &&
			strcmp(cmd, "setopt") != 0 && strcmp(cmd, "unsetopt") != 0 &&
			strcmp(cmd, "emulate") != 0 && strcmp(cmd, "exit") != 0 &&
			strcmp(cmd, "pwd") != 0 && strcmp(cmd, "cd") != 0 &&
			strcmp(cmd, "pushd") != 0 && strcmp(cmd, "popd") != 0 &&
			strcmp(cmd, "umask") != 0 && strcmp(cmd, "whence") != 0 &&
			strcmp(cmd, "which") != 0 && strcmp(cmd, "where") != 0 &&
			strcmp(cmd, "type") != 0 && strcmp(cmd, "hash") != 0 &&
			strcmp(cmd, "rehash") != 0 && strcmp(cmd, "alias") != 0 &&
			strcmp(cmd, "unalias") != 0 && strcmp(cmd, "autoload") != 0 &&
			strcmp(cmd, "unfunction") != 0 && strcmp(cmd, "kill") != 0 &&
			strcmp(cmd, "wait") != 0 && strcmp(cmd, "jobs") != 0 &&
			strcmp(cmd, "fg") != 0 && strcmp(cmd, "bg") != 0 &&
			strcmp(cmd, "disown") != 0 && strcmp(cmd, "ulimit") != 0 &&
			strcmp(cmd, "limit") != 0 && strcmp(cmd, "unlimit") != 0 &&
			strcmp(cmd, "zcompile") != 0)
			c->fn->reads_unknown_globals = 1;
		} else if (ctx->track_locals) {
		    HashNode hn = shfunctab->getnode(shfunctab, (char *)cmd);
		    if (hn && !(hn->flags & DISABLED)) {
			int dup = 0, ci;
			for (ci = 0; ci < ctx->ncalled_shfs; ci++) {
			    if (ctx->called_shfs[ci] == (Shfunc)hn) { dup = 1; break; }
			}
			if (!dup) {
			    if (ctx->ncalled_shfs < 32)
				ctx->called_shfs[ctx->ncalled_shfs++] = (Shfunc)hn;
			    else
				c->fn->reads_unknown_globals = 1;
			}
		    }
		} else {
		    /* Cold-block call to shell function or non-builtin may write any global */
		    c->fn->cold_writes_unknown = 1;
		}
	    } else {
		fj_scan_word_refs(c, cmd, tok, 0);
		c->fn->cold_writes_unknown = 1;
	    }
	    for (k = 1; k < argc && p + k < lim; k++) {
		const char *arg = fj_wc_rawstr(c->eprog, p[k], sb, &tok);
		fj_scan_word_refs(c, arg, tok, 0);
		if (scan_bare_vars) {
		    if (!tok && arg[0] && arg[0] != '-' &&
			fj_is_ident_start((unsigned char)arg[0])) {
			fj_record_lhs_var(c, arg);
		    } else if (tok && strcmp(cmd, "printf") != 0) {
			c->fn->reads_unknown_globals = 1;
		    } else if (!tok && strcmp(cmd, "printf") == 0 &&
			       strcmp(arg, "-v") == 0 && k + 1 < argc && p + k + 1 < lim) {
			char vb[4];
			int vt = 0;
			const char *varg = fj_wc_rawstr(c->eprog, p[k + 1], vb, &vt);
			if (vt) c->fn->reads_unknown_globals = 1;
			else if (varg[0] && fj_is_ident_start((unsigned char)varg[0]))
			    fj_record_lhs_var(c, varg);
		    }
		}
	    }
	}
	break;
    }

    case WC_TYPESET: {
	wordcode tc = *p++;
	int argc = (int)WC_TYPESET_ARGC(tc);
	int k, pa, is_global_flag = 0;
	Wordcode apc;
	ctx->declares_local = 1;
	for (k = 1; k < argc && p + k < lim; k++) {
	    const char *raw = fj_wc_rawstr(c->eprog, p[k], sb, &tok);
	    if (tok) {
		if (raw[0] == Dash || raw[0] == '-') {
		    if (strchr(raw, 'g')) is_global_flag = 1;
		    continue;
		}
		fj_scan_word_refs(c, raw, tok, 0);
		if (!ctx->is_func_tail) ctx->decl_error = 1;
		continue;
	    }
	    if (raw[0] == '-' || raw[0] == '+') {
		if (raw[0] == '-' && strchr(raw, 'g')) is_global_flag = 1;
		continue;
	    }
	    fj_record_cold_decl_name(c, ctx, raw);
	    if (is_global_flag)
		fj_add_ref_global(c, raw, strlen(raw));
	    if (ctx->track_locals && ctx->depth == 1 && !is_global_flag)
		fj_scan_add_local_shadow(c, raw);
	}
	apc = p + argc;
	if (apc < lim) {
	    pa = (int)*apc++;
	    for (k = 0; k < pa && apc < lim; k++) {
		wordcode ac = *apc++;
		int is_arr = (WC_ASSIGN_TYPE(ac) == WC_ASSIGN_ARRAY);
		char nbuf[4];
		const char *nam;
		int ntok = 0;
		if (apc >= lim) break;
		nam = fj_wc_rawstr(c->eprog, *apc++, nbuf, &ntok);
		/* Scan RHS BEFORE shadowing local (so `local x=$x` detects escape!) */
		if (is_arr) {
		    int j, ne = (int)WC_ASSIGN_NUM(ac);
		    for (j = 0; j < ne && apc < lim; j++)
			fj_scan_wc_word(c, *apc++, 0);
		} else if (apc < lim) {
		    fj_scan_wc_word(c, *apc++, 0);
		}
		if (ntok) {
		    if (!ctx->is_func_tail) ctx->decl_error = 1;
		    if (is_global_flag) c->fn->cold_writes_unknown = 1;
		} else {
		    fj_record_cold_decl_name(c, ctx, nam);
		    if (is_global_flag)
			fj_add_ref_global(c, nam, strlen(nam));
		    if (ctx->track_locals && ctx->depth == 1 && !is_global_flag)
			fj_scan_add_local_shadow(c, nam);
		}
	    }
	}
	break;
    }

    case WC_ARITH:
	if (p + 1 < lim)
	    fj_scan_wc_word(c, p[1], 1);
	break;

    case WC_COND:
	fj_walk_cold_cond(c, &p, lim, 0);
	break;

    case WC_IF: {
	wordcode head = *p++;
	Wordcode end = p + WC_IF_SKIP(head);
	if (end > lim) end = lim;
	while (p < end) {
	    wordcode bc = *p++;
	    int btype = WC_IF_TYPE(bc);
	    Wordcode next = p + WC_IF_SKIP(bc);
	    if (next > end) next = end;
	    if (btype == WC_IF_ELSE) {
		fj_walk_cold_list(c, p, next, ctx);
		break;
	    } else if (btype == WC_IF_IF || btype == WC_IF_ELIF) {
		Wordcode cond_end = p;
		while (cond_end < next && wc_code(*cond_end) == WC_LIST) {
		    wordcode lc = *cond_end;
		    cond_end = fj_next_list_item(cond_end);
		    if (WC_LIST_TYPE(lc) & Z_END) break;
		}
		fj_walk_cold_list(c, p, cond_end, ctx);
		fj_walk_cold_list(c, cond_end, next, ctx);
	    } else {
		break;
	    }
	    p = next;
	}
	break;
    }

    case WC_CASE: {
	wordcode head = *p++;
	Wordcode end = p + WC_CASE_SKIP(head);
	if (end > lim) end = lim;
	if (p < end)
	    fj_scan_wc_word(c, *p++, 0);
	while (p < end) {
	    wordcode bc = *p++;
	    Wordcode next = p + WC_CASE_SKIP(bc);
	    int k, nalts;
	    if (next > end) next = end;
	    if (p >= next) break;
	    nalts = (int)*p++;
	    for (k = 0; k < nalts && p + 2 <= next; k++) {
		fj_scan_wc_word(c, p[0], 0);
		p += 2;
	    }
	    fj_walk_cold_list(c, p, next, ctx);
	    p = next;
	}
	break;
    }

    case WC_FOR: {
	wordcode head = *p++;
	int ftype = WC_FOR_TYPE(head);
	Wordcode end = p + WC_FOR_SKIP(head);
	if (end > lim) end = lim;
	if (ftype == WC_FOR_COND) {
	    int k;
	    for (k = 0; k < 3 && p < end; k++)
		fj_scan_wc_word(c, *p++, 1);
	    fj_walk_cold_list(c, p, end, ctx);
	} else {
	    int k, nvars = (p < end) ? (int)*p++ : 0;
	    for (k = 0; k < nvars && p < end; k++)
		fj_record_lhs_var(c, fj_wc_rawstr(c->eprog, *p++, sb, &tok));
	    if (ftype == WC_FOR_LIST && p < end) {
		int nwords = (int)*p++;
		for (k = 0; k < nwords && p < end; k++)
		    fj_scan_wc_word(c, *p++, 0);
	    }
	    fj_walk_cold_list(c, p, end, ctx);
	}
	break;
    }

    case WC_WHILE: {
	wordcode head = *p++;
	Wordcode end = p + WC_WHILE_SKIP(head);
	Wordcode cond_end;
	if (end > lim) end = lim;
	cond_end = p;
	while (cond_end < end && wc_code(*cond_end) == WC_LIST) {
	    wordcode lc = *cond_end;
	    cond_end = fj_next_list_item(cond_end);
	    if (WC_LIST_TYPE(lc) & Z_END) break;
	}
	fj_walk_cold_list(c, p, cond_end, ctx);
	fj_walk_cold_list(c, cond_end, end, ctx);
	break;
    }

    case WC_REPEAT: {
	wordcode head = *p++;
	Wordcode end = p + WC_REPEAT_SKIP(head);
	if (end > lim) end = lim;
	if (p < end)
	    fj_scan_wc_word(c, *p++, 1);
	fj_walk_cold_list(c, p, end, ctx);
	break;
    }

    case WC_CURSH:
    case WC_SUBSH: {
	wordcode head = *p++;
	Wordcode end = p + (wc_code(head) == WC_CURSH ? WC_CURSH_SKIP(head) : WC_SUBSH_SKIP(head));
	if (end > lim) end = lim;
	if (p < end) p++; /* skip extra word reserved for try/always (par_subsh) */
	fj_walk_cold_list(c, p, end, ctx);
	break;
    }

    case WC_TRY: {
	wordcode head = *p++;
	Wordcode end = p + WC_TRY_SKIP(head);
	Wordcode always = (p < lim) ? (p + 1 + WC_TRY_SKIP(*p)) : end;
	if (end > lim) end = lim;
	if (always > end) always = end;
	if (p < end) p++; /* skip always-offset word */
	fj_walk_cold_list(c, p, always, ctx);
	fj_walk_cold_list(c, always, end, ctx);
	break;
    }

    default:
	c->fn->reads_unknown_globals = 1;
	break;
    }
    ctx->depth--;
}

static void
fj_walk_cold_list(struct fj_comp *c, Wordcode start, Wordcode end,
		  struct fj_cold_scan_ctx *ctx)
{
    Wordcode p = start;
    while (p < end && wc_code(*p) == WC_LIST) {
	wordcode lc = *p;
	Wordcode item_next = fj_next_list_item(p);
	if (item_next > end) item_next = end;
	if (WC_LIST_TYPE(lc) & Z_SIMPLE) {
	    if (p + 2 <= item_next)
		fj_walk_cold_cmd(c, p + 2, item_next, ctx);
	} else {
	    Wordcode sp = p + 1;
	    while (sp < item_next && wc_code(*sp) == WC_SUBLIST) {
		wordcode sc = *sp++;
		Wordcode sn = sp + WC_SUBLIST_SKIP(sc);
		if (sn > item_next) sn = item_next;
		if (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_SIMPLE) {
		    if (sp + 1 <= sn)
			fj_walk_cold_cmd(c, sp + 1, sn, ctx);
		} else {
		    Wordcode pp = sp;
		    while (pp < sn && wc_code(*pp) == WC_PIPE) {
			wordcode pc = *pp++;
			int ptype = WC_PIPE_TYPE(pc);
			Wordcode pn = sn;
			if (ptype == WC_PIPE_MID && pp < sn) {
			    wordcode pskip = *pp++;
			    pn = pp - 1 + pskip;
			}
			if (pn > sn) pn = sn;
			fj_walk_cold_cmd(c, pp, pn, ctx);
			pp = pn;
			if (ptype == WC_PIPE_END) break;
		    }
		}
		sp = sn;
		if (WC_SUBLIST_TYPE(sc) == WC_SUBLIST_END) break;
	    }
	}
	p = item_next;
	if (WC_LIST_TYPE(lc) & Z_END) break;
    }
}

static int
fj_emit_cold_block(struct fj_comp *c, Wordcode start_pc, Wordcode stop_pc,
		   Wordcode scan_end, int is_self_ended, int is_func_tail)
{
    struct fj_cold_scan_ctx ctx;
    int cs_idx;
    Wordcode lim = scan_end ? scan_end : (stop_pc ? stop_pc : c->prog_end);
    if (c->ncoldsites >= FJ_MAX_COLDSITES) {
	fj_fail(c, "too many cold sites");
	return 0;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.is_func_tail = is_func_tail;
    fj_walk_cold_list(c, start_pc, lim, &ctx);
    if (ctx.unsafe_cold) {
	fj_fail(c, "cold block alters traps/getopts/disables/options");
	return 0;
    }
    if (!is_func_tail && ctx.mutates_pparams) {
	fj_fail(c, "cold non-tail shift/set");
	return 0;
    }
    if (!is_func_tail && ctx.decl_error) {
	fj_fail(c, "cold non-tail local decl");
	return 0;
    }
    cs_idx = c->ncoldsites++;
    c->coldsites[cs_idx].start_pc = start_pc;
    c->coldsites[cs_idx].stop_pc = is_self_ended ? NULL : stop_pc;
    c->coldsites[cs_idx].is_tail = (uint8_t)is_self_ended;
    c->coldsites[cs_idx].is_func_tail = (uint8_t)is_func_tail;
    c->coldsites[cs_idx].loop_depth = (uint8_t)c->loop_depth;
    c->coldsites[cs_idx].nlocals_live = (uint8_t)c->nlocals;
    c->fn->has_cold = 1;

    {
	int brk_lbl = (c->loop_depth > 0) ? c->loops[c->loop_depth - 1].break_lbl : -1;
	int cnt_lbl = (c->loop_depth > 0) ? c->loops[c->loop_depth - 1].cont_lbl : -1;
	fj_emit(c, FOP_EXEC_COLD, (uint8_t)is_self_ended, (int16_t)cs_idx,
		brk_lbl, (int64_t)cnt_lbl);
    }
    return 1;
}

/* Exact wordcode-based escape analyzer for non-JIT callees: tracks callee's own
 * top-level local declarations and transitive Shfunc calls with zero false positives
 * from English error messages or shadowed loop indices. */
static int
fj_eprog_disjoint_from_locals_r(const struct fj_func *caller,
				Shfunc callee_shf,
				Shfunc *visited, int *nvisited_p,
				uint64_t esc_mask[2])
{
    Eprog ep;
    Wordcode prog_end;
    struct fj_comp *scan;
    struct fj_func dummy_fn;
    struct fj_cold_scan_ctx ctx;
    int i, j;

    if (!callee_shf || !callee_shf->funcdef || !callee_shf->funcdef->prog) {
	esc_mask[0] = ~0ULL;
	esc_mask[1] = ~0ULL;
	return 0;
    }
    if (caller->nlocals == 0)
	return 1;
    ep = callee_shf->funcdef;
    if (ep->strs && (const char *)ep->strs > (const char *)ep->prog)
	prog_end = (Wordcode)ep->strs;
    else
	prog_end = ep->prog + (ep->len / (int)sizeof(wordcode));

    scan = (struct fj_comp *)calloc(1, sizeof(*scan));
    if (!scan) {
	esc_mask[0] = ~0ULL;
	esc_mask[1] = ~0ULL;
	return 0;
    }
    memset(&dummy_fn, 0, sizeof(dummy_fn));
    memset(&ctx, 0, sizeof(ctx));
    scan->fn = &dummy_fn;
    scan->eprog = ep;
    scan->prog_end = prog_end;
    ctx.is_func_tail = 1;
    ctx.track_locals = 1;

    fj_walk_cold_list(scan, ep->prog, prog_end, &ctx);

    if (dummy_fn.reads_unknown_globals) {
	if (fj_debug())
	    fprintf(stderr, "  [fjit-esc] %s -> nonjit %s: reads_unknown_globals\n",
		    caller->shf ? caller->shf->node.nam : "?", callee_shf->node.nam);
	esc_mask[0] = ~0ULL;
	esc_mask[1] = ~0ULL;
    } else {
	for (i = 0; i < caller->nlocals; i++) {
	    for (j = 0; j < scan->nref_globals; j++) {
		if (strcmp(caller->locals[i].name, scan->ref_globals[j]) == 0) {
		    if (fj_debug())
			fprintf(stderr, "  [fjit-esc] %s local '%s' -> nonjit %s\n",
				caller->shf ? caller->shf->node.nam : "?",
				caller->locals[i].name, callee_shf->node.nam);
		    esc_mask[i >> 6] |= (1ULL << (i & 63));
		    break;
		}
	    }
	}
    }
    for (i = 0; i < scan->nlocals; i++) free(scan->locals[i].name);
    for (i = 0; i < scan->nref_globals; i++) free(scan->ref_globals[i]);
    free(scan);

    if (esc_mask[0] == ~0ULL && esc_mask[1] == ~0ULL)
	return 0;

    for (i = 0; i < ctx.ncalled_shfs; i++) {
	Shfunc gshf = ctx.called_shfs[i];
	struct fj_func *gfn = (gshf->funcdef && gshf->funcdef->prog)
	    ? fj_cache_lookup(gshf->funcdef->prog, 0) : NULL;
	fj_check_callee_sound_r(caller, gshf, gfn, visited, nvisited_p, esc_mask);
    }
    return (esc_mask[0] | esc_mask[1]) == 0;
}

/* Check special array init forms: ("${(@s::)var}"), ("${(@ps:\n:)var}"), ("$@") */
static int
fj_match_special_arr_word(struct fj_comp *c, const char *raw, int htok,
			  int *kind_out, int *sv_out)
{
    if (!htok) return 0;
    /* "$@" -> kind 3 */
    if (raw[0] == Dnull && raw[1] == Qstring && raw[2] == '@' &&
	raw[3] == Dnull && raw[4] == '\0') {
	*kind_out = 3;
	*sv_out = 0;
	return 1;
    }
    /* "${(@s::)var}" or ${(s::)var} -> kind 1 (charsplit) */
    {
	const char *p = raw;
	int quoted = 0;
	if (*p == Dnull) { quoted = 1; p++; }
	if ((*p == Qstring || *p == String) && p[1] == Inbrace &&
	    (p[2] == Inpar || p[2] == '(')) {
	    const char *f = p + 3;
	    int is_charsplit = 0, is_linesplit = 0;
	    if ((f[0] == '@' && f[1] == 's' && f[2] == ':' && f[3] == ':' &&
		 (f[4] == Outpar || f[4] == ')')) ||
		(f[0] == 's' && f[1] == ':' && f[2] == ':' &&
		 (f[3] == Outpar || f[3] == ')'))) {
		is_charsplit = 1;
		f += (f[0] == '@') ? 5 : 4;
	    } else if (f[0] == '@' && f[1] == 'p' && f[2] == 's' && f[3] == ':' &&
		       ((f[4] == Bnull && f[5] == '\\' && f[6] == 'n' && f[7] == ':') ||
			(f[4] == '\\' && f[5] == 'n' && f[6] == ':'))) {
		is_linesplit = 1;
		f += (f[4] == Bnull) ? 9 : 8;
	    }
	    if (is_charsplit || is_linesplit) {
		const char *vs = f;
		int sv = -1;
		if (*vs >= '1' && *vs <= '9' && vs[1] == Outbrace &&
		    ((!quoted && vs[2] == '\0') || (quoted && vs[2] == Dnull && vs[3] == '\0'))) {
		    sv = fj_intern_sval(c, SV_ARG, 0, (int16_t)(*vs - '0'), 0, 0);
		} else if (fj_is_ident_start((unsigned char)*vs)) {
		    const char *ve = vs;
		    while (fj_is_ident_char((unsigned char)*ve)) ve++;
		    if (*ve == Outbrace &&
			((!quoted && ve[1] == '\0') || (quoted && ve[1] == Dnull && ve[2] == '\0'))) {
			sv = fj_sval_for_var(c, vs, (size_t)(ve - vs));
		    }
		}
		if (sv >= 0) {
		    *kind_out = is_charsplit ? 1 : 2;
		    *sv_out = sv;
		    return 1;
		}
	    }
	}
    }
    return 0;
}

static void
fj_compile_one_assign(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode ac = *(*pc_p)++;
    int is_arr = (WC_ASSIGN_TYPE(ac) == WC_ASSIGN_ARRAY);
    int is_inc = (WC_ASSIGN_TYPE2(ac) == WC_ASSIGN_INC);
    int htok = 0;
    char nsbuf[4];
    const char *nraw = fj_wc_rawstr(c->eprog, *(*pc_p)++, nsbuf, &htok);

    /* Check plain var name vs var[sub] */
    const char *br = NULL;
    const char *name_start = nraw;
    size_t nlen = 0;
    {
	const char *p = nraw;
	if (!fj_is_ident_start((unsigned char)*p)) { fj_fail(c, "bad assign lhs"); return; }
	while (fj_is_ident_char((unsigned char)*p)) p++;
	nlen = (size_t)(p - name_start);
	if (*p == Inbrack || *p == '[') br = p;
	else if (*p != '\0') { fj_fail(c, "complex assign lhs"); return; }
    }

    if (!is_arr) {
	int vtok = 0;
	char vsbuf[4];
	const char *vraw = fj_wc_rawstr(c->eprog, *(*pc_p)++, vsbuf, &vtok);
	int sv;

	if (br) {
	    /* Element assignment: arr[idx]=v, arr[idx]+=v, map[$x,$y]=v, map[$k]=v */
	    const char *s1 = br + 1;
	    const char *br_end = NULL, *comma = NULL, *sc = s1;
	    int depth_b = 1;
	    while (*sc && depth_b > 0) {
		if (*sc == Inbrack || *sc == '[') depth_b++;
		else if (*sc == Outbrack || *sc == ']') {
		    depth_b--;
		    if (depth_b == 0) { br_end = sc; break; }
		} else if (depth_b == 1 && (*sc == Comma || *sc == ',')) {
		    comma = sc;
		}
		sc++;
	    }
	    if (!br_end || br_end[1] != '\0') { fj_fail(c, "bad assign subscript"); return; }

	    int li = fj_find_local(c, name_start, nlen);
	    if (li >= 0) {
		if (c->locals[li].kind != LK_ARR || comma) {
		    fj_fail(c, "bad local array elem assign");
		    return;
		}
		int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
		uint8_t aflags;
		sv = fj_compile_sval(c, vraw, vtok);
		if (sv < 0) { fj_fail(c, "bad local arr elem rhs"); return; }
		aflags = (uint8_t)((is_inc ? 1 : 0) |
				   (fj_sval_uses_slot(c->svals, c->tmpls, sv, 1,
						      c->locals[li].slot) ? 2 : 0));
		fj_emit(c, FOP_ASSIGN_LARR_ELEM, aflags,
			(int16_t)c->locals[li].slot, sv, (int64_t)ti);
		return;
	    }
	    {
		int gi = fj_intern_gpm(c, name_start, nlen);
		if (gi < 0) return;
		c->gpm_meta[gi].is_written = 1;
		Param cur_pm = psh_pm_resolve_std(c->gpm_meta[gi].name,
						  c->gpm_meta[gi].nlen,
						  c->gpm_meta[gi].hv);
		if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_HASHED) {
		    if (is_inc) { fj_fail(c, "assoc elem += unsupported"); return; }
		    c->gpm_meta[gi].is_assoc = 1;
		    if (comma &&
			fj_assoc_is_i2_atom(c, s1, (size_t)(comma - s1)) &&
			fj_assoc_is_i2_atom(c, comma + 1, (size_t)(br_end - (comma + 1)))) {
			int tx = fj_compile_math_to_tint(c, s1, (size_t)(comma - s1));
			int ty = fj_compile_math_to_tint(c, comma + 1,
							 (size_t)(br_end - (comma + 1)));
			sv = fj_compile_sval(c, vraw, vtok);
			if (sv < 0) { fj_fail(c, "bad assoc rhs"); return; }
			fj_emit(c, FOP_ASSOC_SET_I2, 0, (int16_t)gi, sv,
				(((int64_t)tx) << 16) | (int64_t)ty);
			return;
		    } else {
			int ksv = fj_compile_assoc_key_sval(c, s1, (size_t)(br_end - s1));
			sv = fj_compile_sval(c, vraw, vtok);
			if (ksv < 0 || sv < 0) { fj_fail(c, "bad assoc kv"); return; }
			fj_emit(c, FOP_ASSOC_SET_S, 0, (int16_t)gi, sv, (int64_t)ksv);
			return;
		    }
		}
		if (comma) { fj_fail(c, "comma subscript on non-assoc"); return; }
		{
		    int ti = fj_compile_math_to_tint(c, s1, (size_t)(br_end - s1));
		    sv = fj_compile_sval(c, vraw, vtok);
		    if (sv < 0) { fj_fail(c, "bad global arr elem rhs"); return; }
		    fj_emit(c, FOP_ASSIGN_GARR_ELEM, (uint8_t)is_inc,
			    (int16_t)gi, sv, (int64_t)ti);
		    return;
		}
	    }
	}

	/* Scalar / Numeric assignment: var=val or var+=val */
	{
	    int li = fj_find_local(c, name_start, nlen);
	    if (li >= 0) {
		if (c->locals[li].kind == LK_STR) {
		    uint8_t aflags;
		    sv = fj_compile_sval(c, vraw, vtok);
		    if (sv < 0) { fj_fail(c, "unsupported scalar assign rhs"); return; }
		    c->str_const_lit[c->locals[li].slot] = -1;
		    aflags = (uint8_t)((is_inc ? 1 : 0) |
				       (fj_sval_uses_slot(c->svals, c->tmpls, sv, 0,
							  c->locals[li].slot) ? 2 : 0));
		    fj_emit(c, FOP_ASSIGN_LSTR, aflags,
			    (int16_t)c->locals[li].slot, sv, 0);
		    return;
		}
		if (c->locals[li].kind == LK_INT || c->locals[li].kind == LK_FLT) {
		    int is_flt = (c->locals[li].kind == LK_FLT);
		    if (is_inc) {
			fj_emit(c, is_flt ? FOP_LOAD_LFLT : FOP_LOAD_LINT, 0,
				(int16_t)c->locals[li].slot, 0, 0);
			if (!fj_word_is_math_empty(vraw)) {
			    fj_compile_math_str(c, vraw);
			    fj_emit(c, FOP_ADD, 0, 0, 0, 0);
			}
			fj_emit(c, is_flt ? FOP_STORE_LFLT : FOP_STORE_LINT, 0,
				(int16_t)c->locals[li].slot, 0, 0);
			return;
		    }
		    if (fj_word_has_no_dollar(vraw)) {
			struct fj_comp_mark m;
			fj_comp_save(c, &m);
			if (fj_word_is_math_empty(vraw))
			    fj_emit(c, is_flt ? FOP_PUSH_F : FOP_PUSH_I, 0, 0, 0, 0);
			else
			    fj_compile_math_str(c, vraw);
			if (!c->failed) {
			    fj_emit(c, is_flt ? FOP_STORE_LFLT : FOP_STORE_LINT, 0,
				    (int16_t)c->locals[li].slot, 0, 0);
			    return;
			}
			c->failed = 0;
			c->reject_reason = NULL;
			fj_comp_restore(c, &m);
		    }
		    sv = fj_compile_sval(c, vraw, vtok);
		    if (sv < 0) { fj_fail(c, "unsupported numeric assign rhs"); return; }
		    fj_emit(c, is_flt ? FOP_ASSIGN_LFLT_SVAL : FOP_ASSIGN_LINT_SVAL, 0,
			    (int16_t)c->locals[li].slot, sv, 0);
		    return;
		}
		fj_fail(c, "unsupported local scalar/inc assign");
		return;
	    }
	    {
		int gi = fj_intern_gpm(c, name_start, nlen);
		if (gi < 0) return;
		c->gpm_meta[gi].is_written = 1;
		if (is_inc) {
		    Param cur_pm = psh_pm_resolve_std(c->gpm_meta[gi].name,
						      c->gpm_meta[gi].nlen,
						      c->gpm_meta[gi].hv);
		    if (cur_pm && (PM_TYPE(cur_pm->node.flags) == PM_INTEGER ||
				   PM_TYPE(cur_pm->node.flags) == PM_FFLOAT ||
				   PM_TYPE(cur_pm->node.flags) == PM_EFLOAT)) {
			fj_emit(c, FOP_LOAD_GNUM, 0, (int16_t)gi, 0, 0);
			fj_compile_math_str(c, vraw);
			fj_emit(c, FOP_ADD, 0, 0, 0, 0);
			fj_emit(c, FOP_STORE_GNUM, 0, (int16_t)gi, 0, 0);
			return;
		    }
		}
		sv = fj_compile_sval(c, vraw, vtok);
		if (sv < 0) { fj_fail(c, "unsupported scalar assign rhs"); return; }
		fj_emit(c, FOP_ASSIGN_GSTR, (uint8_t)is_inc, (int16_t)gi, sv, 0);
		return;
	    }
	}
    } else {
	/* Array / Assoc assignment: a=(), a+=(e1 ...), a=("${(@s::)x}"), a=(e1 e2 ...) */
	int nelem = (int)WC_ASSIGN_NUM(ac);
	int li, gi = -1, is_local = 0, slot = -1, is_assoc = 0, k;
	if (br) { fj_fail(c, "array assign to subscripted lhs"); return; }
	li = fj_find_local(c, name_start, nlen);
	if (li >= 0) {
	    if (c->locals[li].kind != LK_ARR) { fj_fail(c, "array assign to non-array local"); return; }
	    is_local = 1;
	    slot = c->locals[li].slot;
	} else {
	    gi = fj_intern_gpm(c, name_start, nlen);
	    if (gi < 0) return;
	    c->gpm_meta[gi].is_written = 1;
	    Param cur_pm = psh_pm_resolve_std(c->gpm_meta[gi].name,
					      c->gpm_meta[gi].nlen,
					      c->gpm_meta[gi].hv);
	    if (cur_pm && PM_TYPE(cur_pm->node.flags) == PM_HASHED)
		is_assoc = 1;
	    slot = gi;
	}
	if (is_assoc) {
	    if (nelem == 0 && !is_inc) {
		c->gpm_meta[gi].is_assoc = 1;
		fj_emit(c, FOP_ASSOC_CLEAR, 0, (int16_t)gi, 0, 0);
		return;
	    }
	    fj_fail(c, "non-empty assoc array assign");
	    return;
	}
	if (nelem == 0) {
	    if (!is_inc)
		fj_emit(c, is_local ? FOP_ASSIGN_LARR_CLEAR : FOP_ASSIGN_GARR_CLEAR,
			0, (int16_t)slot, 0, 0);
	    return;
	}
	if (nelem == 1 && !is_inc) {
	    int wtok = 0, skind = 0, ssv = 0;
	    char wsbuf[4];
	    const char *wraw = fj_wc_rawstr(c->eprog, (*pc_p)[0], wsbuf, &wtok);
	    if (fj_match_special_arr_word(c, wraw, wtok, &skind, &ssv)) {
		(*pc_p)++;
		if (skind == 1) {
		    fj_emit(c, is_local ? FOP_ASSIGN_LARR_CHARSPLIT : FOP_ASSIGN_GARR_CHARSPLIT,
			    (uint8_t)(wraw[0] == Dnull), (int16_t)slot, ssv, 0);
		    return;
		}
		if (skind == 2 && is_local) {
		    fj_emit(c, FOP_ASSIGN_LARR_LINESPLIT, 0, (int16_t)slot, ssv, 0);
		    return;
		}
		if (skind == 3 && is_local) {
		    fj_emit(c, FOP_ASSIGN_LARR_PPARAMS, 0, (int16_t)slot, 0, 0);
		    return;
		}
		fj_fail(c, "unsupported special arr assign");
		return;
	    }
	}
	{
	    int svs[64];
	    if (!is_inc && nelem > 64) {
		fj_fail(c, "large array assign");
		return;
	    }
	    if (!is_inc) {
		for (k = 0; k < nelem; k++) {
		    int wtok = 0;
		    char wsbuf[4];
		    const char *wraw = fj_wc_rawstr(c->eprog, *(*pc_p)++, wsbuf, &wtok);
		    svs[k] = fj_compile_sval(c, wraw, wtok);
		    if (svs[k] < 0) { fj_fail(c, "unsupported arr elem in (...)"); return; }
		    if (fj_sval_uses_slot(c->svals, c->tmpls, svs[k],
					  is_local ? 1 : 2, slot)) {
			fj_fail(c, "self-referencing array assign");
			return;
		    }
		}
		fj_emit(c, is_local ? FOP_ASSIGN_LARR_CLEAR : FOP_ASSIGN_GARR_CLEAR,
			0, (int16_t)slot, 0, 0);
		for (k = 0; k < nelem; k++)
		    fj_emit(c, is_local ? FOP_ASSIGN_LARR_PUSH : FOP_ASSIGN_GARR_PUSH,
			    0, (int16_t)slot, svs[k], 0);
	    } else {
		for (k = 0; k < nelem; k++) {
		    int wtok = 0;
		    char wsbuf[4];
		    const char *wraw = fj_wc_rawstr(c->eprog, *(*pc_p)++, wsbuf, &wtok);
		    int sv = fj_compile_sval(c, wraw, wtok);
		    if (sv < 0) { fj_fail(c, "unsupported arr elem in (...)"); return; }
		    fj_emit(c, is_local ? FOP_ASSIGN_LARR_PUSH : FOP_ASSIGN_GARR_PUSH,
			    0, (int16_t)slot, sv, 0);
		}
	    }
	}
    }
}

static int
fj_name_is_unsafe_local(const char *name)
{
    Param old = (Param)gethashnode2(realparamtab, (char *)name);
    if (old && ((old->node.flags & (PM_SPECIAL | PM_TIED | PM_READONLY |
				    PM_RESTRICTED | PM_HIDE | PM_HIDEVAL |
				    PM_EXPORTED | PM_AUTOLOAD)) ||
		old->env != NULL))
	return 1;
    /* Also reject well-known Zsh special / locale / completion / ZLE names
     * even if currently unset or module-autoloadable */
    if (strcmp(name, "IFS") == 0 || strcmp(name, "LC_ALL") == 0 ||
	strcmp(name, "LC_CTYPE") == 0 || strcmp(name, "LANG") == 0 ||
	strcmp(name, "HOME") == 0 || strcmp(name, "PATH") == 0 ||
	strcmp(name, "path") == 0 || strcmp(name, "OPTIND") == 0 ||
	strcmp(name, "OPTARG") == 0 || strcmp(name, "SECONDS") == 0 ||
	strcmp(name, "EPOCHSECONDS") == 0 || strcmp(name, "EPOCHREALTIME") == 0 ||
	strcmp(name, "RANDOM") == 0 || strcmp(name, "SRANDOM") == 0 ||
	strcmp(name, "LINENO") == 0 || strcmp(name, "ERRNO") == 0 ||
	strcmp(name, "MATCH") == 0 || strcmp(name, "MBEGIN") == 0 ||
	strcmp(name, "MEND") == 0 || strcmp(name, "match") == 0 ||
	strcmp(name, "mbegin") == 0 || strcmp(name, "mend") == 0 ||
	strcmp(name, "ARGC") == 0 || strcmp(name, "argv") == 0 ||
	strcmp(name, "status") == 0 || strcmp(name, "pipestatus") == 0 ||
	strcmp(name, "compstate") == 0 || strcmp(name, "words") == 0 ||
	strcmp(name, "PREFIX") == 0 || strcmp(name, "SUFFIX") == 0 ||
	strcmp(name, "BUFFER") == 0 || strcmp(name, "CURSOR") == 0)
	return 1;
    return 0;
}

static void
fj_compile_typeset(struct fj_comp *c, Wordcode cmdpc)
{
    wordcode code = *cmdpc++;
    int argc = (int)WC_TYPESET_ARGC(code);
    int i, postassigns;
    char sbuf[4];
    int htok = 0;
    const char *cmd = fj_wc_rawstr(c->eprog, cmdpc[0], sbuf, &htok);
    uint8_t lkind = LK_STR;
    uint8_t fprec = 10;
    Wordcode apc;

    if (htok) { fj_fail(c, "tokenized typeset cmd"); return; }
    if (strcmp(cmd, "integer") == 0) lkind = LK_INT;
    else if (strcmp(cmd, "float") == 0) lkind = LK_FLT;
    else if (strcmp(cmd, "local") != 0 && strcmp(cmd, "typeset") != 0) {
	fj_fail(c, "unsupported typeset builtin");
	return;
    }

    {
	int seen_var = 0;
	for (i = 1; i < argc; i++) {
	    char fbuf[4], fdec[64];
	    int ftok = 0;
	    size_t flen = 0;
	    const char *fl_raw = fj_wc_rawstr(c->eprog, cmdpc[i], fbuf, &ftok);
	    const char *fl = fl_raw;
	    if (ftok) {
		if (!fj_decode_literal(fl_raw, fdec, sizeof(fdec), &flen)) {
		    fj_fail(c, "tokenized typeset flag");
		    return;
		}
		fl = fdec;
	    } else {
		flen = strlen(fl);
	    }
	    if (!seen_var && fl[0] == '-') {
		const char *fp = fl + 1;
		if (*fp == '-') {
		    if (fp[1] == '\0') { seen_var = 1; continue; }
		    fj_fail(c, "unsupported --flag in typeset");
		    return;
		}
		while (*fp) {
		    if (*fp == 'i') lkind = LK_INT;
		    else if (*fp == 'F') lkind = LK_FLT;
		    else if (*fp == 'a') lkind = LK_ARR;
		    else { fj_fail(c, "unsupported typeset flag"); return; }
		    fp++;
		}
	    } else if (!seen_var && lkind == LK_FLT && fl[0] >= '0' && fl[0] <= '9') {
		int pval = atoi(fl);
		if (pval < 1 || pval > 30) { fj_fail(c, "bad float prec"); return; }
		fprec = (uint8_t)pval;
	    } else if (flen > 0 && fj_is_ident_start((unsigned char)fl[0])) {
		size_t k;
		for (k = 1; k < flen; k++) {
		    if (!fj_is_ident_char((unsigned char)fl[k])) {
			fj_fail(c, "invalid bare local name");
			return;
		    }
		}
		if (fj_name_is_unsafe_local(fl)) {
		    fj_fail(c, "bare local special shadowing");
		    return;
		}
		if (fj_find_local(c, fl, flen) >= 0) {
		    fj_fail(c, "redeclared bare local");
		    return;
		}
		seen_var = 1;
		{
		    int li = fj_add_local(c, fl, flen, lkind, fprec);
		    if (li < 0) return;
		    if (lkind == LK_INT) {
			fj_emit(c, FOP_PUSH_I, 0, 0, 0, 0);
			fj_emit(c, FOP_STORE_LINT, 0, (int16_t)c->locals[li].slot, 0, 0);
		    } else if (lkind == LK_FLT) {
			fj_emit(c, FOP_PUSH_F, 0, 0, 0, 0);
			fj_emit(c, FOP_STORE_LFLT, 0, (int16_t)c->locals[li].slot, 0, 0);
		    } else if (lkind == LK_STR) {
			int zli = fj_intern_lit(c, "", 0);
			int zsv = fj_intern_sval(c, SV_LIT, 0, (int16_t)zli, 0, 0);
			fj_emit(c, FOP_ASSIGN_LSTR, 0, (int16_t)c->locals[li].slot, zsv, 0);
		    } else {
			fj_emit(c, FOP_ASSIGN_LARR_CLEAR, 0, (int16_t)c->locals[li].slot, 0, 0);
		    }
		}
	    } else {
		fj_fail(c, "unexpected positional arg to typeset");
		return;
	    }
	}
    }

    apc = cmdpc + argc;
    postassigns = (int)*apc++;
    for (i = 0; i < postassigns; i++) {
	wordcode ac = *apc++;
	int is_arr = (WC_ASSIGN_TYPE(ac) == WC_ASSIGN_ARRAY);
	int no_eq = (!is_arr && WC_ASSIGN_TYPE2(ac) == WC_ASSIGN_INC);
	char nbuf[4];
	int ntok = 0;
	const char *nam = fj_wc_rawstr(c->eprog, *apc++, nbuf, &ntok);
	size_t nl;
	if (ntok) { fj_fail(c, "tokenized local name"); return; }
	nl = strlen(nam);
	if (!nl || !fj_is_ident_start((unsigned char)nam[0])) {
	    fj_fail(c, "invalid local name");
	    return;
	}
	{
	    size_t k;
	    for (k = 1; k < nl; k++)
		if (!fj_is_ident_char((unsigned char)nam[k])) {
		    fj_fail(c, "invalid local name char");
		    return;
		}
	}
	/* Special safe handling for `local LC_ALL=C` under nomultibyte */
	if (nl == 6 && memcmp(nam, "LC_ALL", 6) == 0 && !is_arr && !no_eq &&
	    c->branch_depth == 0 && c->loop_depth == 0) {
	    char vbuf[4];
	    int vtok = 0;
	    const char *vraw = fj_wc_rawstr(c->eprog, *apc++, vbuf, &vtok);
	    if (!vtok && strcmp(vraw, "C") == 0 && c->cur_nomb) {
		c->fn->opt_lc_all_c = 1;
		continue;
	    }
	    fj_fail(c, "unsupported local LC_ALL");
	    return;
	}
	if (fj_name_is_unsafe_local(nam)) {
	    fj_fail(c, "local special shadowing");
	    return;
	}

	if (!is_arr) {
	    wordcode vwc = *apc++;
	    if (no_eq) {
		if (fj_find_local(c, nam, nl) >= 0) {
		    fj_fail(c, "redeclared bare local");
		    return;
		}
		int li = fj_add_local(c, nam, nl, lkind, fprec);
		if (li < 0) return;
		/* Re-zero if re-entered in a loop/branch */
		if (lkind == LK_INT) {
		    fj_emit(c, FOP_PUSH_I, 0, 0, 0, 0);
		    fj_emit(c, FOP_STORE_LINT, 0, (int16_t)c->locals[li].slot, 0, 0);
		} else if (lkind == LK_FLT) {
		    fj_emit(c, FOP_PUSH_F, 0, 0, 0, 0);
		    fj_emit(c, FOP_STORE_LFLT, 0, (int16_t)c->locals[li].slot, 0, 0);
		} else if (lkind == LK_STR) {
		    int zli = fj_intern_lit(c, "", 0);
		    int zsv = fj_intern_sval(c, SV_LIT, 0, (int16_t)zli, 0, 0);
		    fj_emit(c, FOP_ASSIGN_LSTR, 0, (int16_t)c->locals[li].slot, zsv, 0);
		} else {
		    fj_emit(c, FOP_ASSIGN_LARR_CLEAR, 0, (int16_t)c->locals[li].slot, 0, 0);
		}
	    } else {
		char vbuf[4];
		int vtok = 0;
		const char *vraw = fj_wc_rawstr(c->eprog, vwc, vbuf, &vtok);
		if ((lkind == LK_INT || lkind == LK_FLT) && fj_word_has_no_dollar(vraw)) {
		    /* Static math RHS (no '$'): in Zsh, typeset creates the new
		     * numeric local (0) first and then evaluates the math expr. */
		    int li = fj_add_local(c, nam, nl, lkind, fprec);
		    struct fj_comp_mark m;
		    int is_flt = (lkind == LK_FLT);
		    if (li < 0) return;
		    fj_comp_save(c, &m);
		    if (fj_word_is_math_empty(vraw))
			fj_emit(c, is_flt ? FOP_PUSH_F : FOP_PUSH_I, 0, 0, 0, 0);
		    else
			fj_compile_math_str(c, vraw);
		    if (!c->failed) {
			fj_emit(c, is_flt ? FOP_STORE_LFLT : FOP_STORE_LINT, 0,
				(int16_t)c->locals[li].slot, 0, 0);
		    } else {
			int sv;
			c->failed = 0;
			c->reject_reason = NULL;
			fj_comp_restore(c, &m);
			sv = fj_compile_sval(c, vraw, vtok);
			if (sv < 0) { fj_fail(c, "unsupported local numeric init rhs"); return; }
			fj_emit(c, is_flt ? FOP_ASSIGN_LFLT_SVAL : FOP_ASSIGN_LINT_SVAL, 0,
				(int16_t)c->locals[li].slot, sv, 0);
		    }
		} else {
		    /* Evaluate RHS BEFORE adding name to locals[] so `local x=$x` reads outer x! */
		    int sv = fj_compile_sval(c, vraw, vtok);
		    int li;
		    if (sv < 0) { fj_fail(c, "unsupported local init rhs"); return; }
		    li = fj_add_local(c, nam, nl, lkind, fprec);
		    if (li < 0) return;
		    if (lkind == LK_INT)
			fj_emit(c, FOP_ASSIGN_LINT_SVAL, 0, (int16_t)c->locals[li].slot, sv, 0);
		    else if (lkind == LK_FLT)
			fj_emit(c, FOP_ASSIGN_LFLT_SVAL, 0, (int16_t)c->locals[li].slot, sv, 0);
		    else if (lkind == LK_STR) {
			uint8_t aflags = fj_sval_uses_slot(c->svals, c->tmpls, sv, 0,
							   c->locals[li].slot) ? 2 : 0;
			if (c->svals[sv].kind == SV_LIT)
			    c->str_const_lit[c->locals[li].slot] = c->svals[sv].a;
			else
			    c->str_const_lit[c->locals[li].slot] = -1;
			fj_emit(c, FOP_ASSIGN_LSTR, aflags, (int16_t)c->locals[li].slot, sv, 0);
		    }
		    else { fj_fail(c, "scalar init for local -a"); return; }
		}
	    }
	} else {
	    int nelem = (int)WC_ASSIGN_NUM(ac);
	    int li, k;
	    if (lkind != LK_ARR) { fj_fail(c, "array init for non-array local"); return; }
	    li = fj_add_local(c, nam, nl, LK_ARR, 0);
	    if (li < 0) return;
	    if (nelem == 0) {
		fj_emit(c, FOP_ASSIGN_LARR_CLEAR, 0, (int16_t)c->locals[li].slot, 0, 0);
	    } else if (nelem == 1) {
		int wtok = 0, skind = 0, ssv = 0;
		char wbuf[4];
		const char *wraw = fj_wc_rawstr(c->eprog, apc[0], wbuf, &wtok);
		if (fj_match_special_arr_word(c, wraw, wtok, &skind, &ssv)) {
		    apc++;
		    if (skind == 1)
			fj_emit(c, FOP_ASSIGN_LARR_CHARSPLIT, (uint8_t)(wraw[0] == Dnull),
				(int16_t)c->locals[li].slot, ssv, 0);
		    else if (skind == 2)
			fj_emit(c, FOP_ASSIGN_LARR_LINESPLIT, 0, (int16_t)c->locals[li].slot, ssv, 0);
		    else
			fj_emit(c, FOP_ASSIGN_LARR_PPARAMS, 0, (int16_t)c->locals[li].slot, 0, 0);
		    continue;
		}
		{
		    int sv = fj_compile_sval(c, wraw, wtok);
		    apc++;
		    if (sv < 0) { fj_fail(c, "unsupported local -a elem"); return; }
		    fj_emit(c, FOP_ASSIGN_LARR_CLEAR, 0, (int16_t)c->locals[li].slot, 0, 0);
		    fj_emit(c, FOP_ASSIGN_LARR_PUSH, 0, (int16_t)c->locals[li].slot, sv, 0);
		}
	    } else {
		fj_emit(c, FOP_ASSIGN_LARR_CLEAR, 0, (int16_t)c->locals[li].slot, 0, 0);
		for (k = 0; k < nelem; k++) {
		    int wtok = 0;
		    char wbuf[4];
		    const char *wraw = fj_wc_rawstr(c->eprog, *apc++, wbuf, &wtok);
		    int sv = fj_compile_sval(c, wraw, wtok);
		    if (sv < 0) { fj_fail(c, "unsupported local -a elem"); return; }
		    fj_emit(c, FOP_ASSIGN_LARR_PUSH, 0, (int16_t)c->locals[li].slot, sv, 0);
		}
	    }
	}
    }
    fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
}

static void
fj_compile_cond(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode code = *(*pc_p)++;
    int ctype = WC_COND_TYPE(code);
    char sbuf1[4], sbuf2[4];
    int tok1 = 0, tok2 = 0;

    switch (ctype) {
    case COND_NOT:
	fj_compile_cond(c, pc_p);
	fj_emit(c, FOP_NOT_STATUS, 0, 0, 0, 0);
	return;

    case COND_AND: {
	int skip_lbl = fj_new_lbl(c);
	fj_compile_cond(c, pc_p);
	fj_emit(c, FOP_JSTATUS_NZ, 0, (int16_t)skip_lbl, 0, 0);
	fj_compile_cond(c, pc_p);
	fj_emit_lbl(c, skip_lbl);
	return;
    }

    case COND_OR: {
	int skip_lbl = fj_new_lbl(c);
	fj_compile_cond(c, pc_p);
	fj_emit(c, FOP_JSTATUS_Z, 0, (int16_t)skip_lbl, 0, 0);
	fj_compile_cond(c, pc_p);
	fj_emit_lbl(c, skip_lbl);
	return;
    }

    case 'n':
    case 'z': {
	const char *r1 = fj_wc_rawstr(c->eprog, *(*pc_p)++, sbuf1, &tok1);
	int sv = fj_compile_sval(c, r1, tok1);
	if (sv < 0) { fj_fail(c, "unsupported [[ -n/-z ]] arg"); return; }
	/* Fast direct path for [[ -n ${landmarks[$x,$y]-} ]] */
	if (ctype == 'n' && c->svals[sv].kind == SV_ASSOC_GET_I2) {
	    fj_emit(c, FOP_ASSOC_HAS_I2, 0, c->svals[sv].a, 0,
		    (((int64_t)c->svals[sv].b) << 16) | (int64_t)c->svals[sv].c);
	    return;
	}
	fj_emit(c, FOP_COND_NONEMPTY, 0, (int16_t)sv, (ctype == 'z') ? 1 : 0, 0);
	return;
    }

    case 'o': {
	const char *r1 = fj_wc_rawstr(c->eprog, *(*pc_p)++, sbuf1, &tok1);
	if (!tok1 && strcmp(r1, "multibyte") == 0) {
	    fj_emit(c, FOP_COND_OPT_MB, 0, 0, 0, 0);
	    return;
	}
	if (!tok1 && (strcmp(r1, "nomultibyte") == 0 || strcmp(r1, "no_multibyte") == 0)) {
	    fj_emit(c, FOP_COND_OPT_MB, 0, 1, 0, 0);
	    return;
	}
	fj_fail(c, "unsupported [[ -o ]]");
	return;
    }

    case COND_STREQ:
    case COND_STRDEQ:
    case COND_STRNEQ: {
	const char *r1 = fj_wc_rawstr(c->eprog, (*pc_p)[0], sbuf1, &tok1);
	const char *r2 = fj_wc_rawstr(c->eprog, (*pc_p)[1], sbuf2, &tok2);
	int neg = (ctype == COND_STRNEQ) ? 1 : 0;
	int lsv;
	*pc_p += 3; /* lhs, rhs, pat_idx */
	lsv = fj_compile_sval(c, r1, tok1);
	if (lsv < 0) { fj_fail(c, "unsupported [[ == ]] lhs"); return; }

	/* 1) Dynamic prefix pattern: "$var"* */
	{
	    size_t r2l = strlen(r2);
	    if (tok2 && r2l >= 2 && r2[r2l - 1] == Star) {
		char ptmp[256];
		if (r2l - 1 < sizeof(ptmp)) {
		    int psv;
		    int save_nins = c->nins;
		    int save_fail = c->failed;
		    memcpy(ptmp, r2, r2l - 1);
		    ptmp[r2l - 1] = '\0';
		    psv = fj_compile_sval(c, ptmp, 1);
		    if (psv >= 0 && !c->failed) {
			fj_emit(c, FOP_COND_PREFIX_DYN, (uint8_t)neg,
				(int16_t)lsv, psv, 0);
			return;
		    }
		    c->nins = save_nins;
		    c->failed = save_fail;
		}
	    }
	}

	/* 1b) Dynamic glob variable pattern: ${~gvar} (e.g. [[ $value == ${~_zjson_number_pattern} ]]) */
	if (tok2 && (r2[0] == String || r2[0] == Qstring) && r2[1] == Inbrace &&
	    (r2[2] == Tilde || r2[2] == '~') && fj_is_ident_start((unsigned char)r2[3])) {
	    const char *vs = r2 + 3, *ve = vs;
	    while (fj_is_ident_char((unsigned char)*ve)) ve++;
	    if (*ve == Outbrace && ve[1] == '\0' &&
		fj_find_local(c, vs, (size_t)(ve - vs)) < 0) {
		int gi = fj_intern_gpm(c, vs, (size_t)(ve - vs));
		if (gi >= 0) {
		    fj_emit(c, FOP_COND_PAT_VAR, (uint8_t)neg, (int16_t)lsv, gi, 0);
		    return;
		}
	    }
	}

	/* 2) Pattern bmap (classes, *c*, *lit, lit*, (a|b)) */
	if (tok2) {
	    struct fj_bmap bm;
	    if (fj_parse_pattern(c, r2, &bm)) {
		int bmi = fj_intern_bmap(c, &bm);
		if (bmi < 0) return;
		fj_emit(c, FOP_COND_BMAP, (uint8_t)neg, (int16_t)lsv, bmi, 0);
		return;
	    }
	}

	/* 3) Plain string equality (literal or variable) */
	{
	    int rsv = fj_compile_sval(c, r2, tok2);
	    if (rsv < 0) { fj_fail(c, "unsupported [[ == ]] rhs"); return; }
	    fj_emit(c, FOP_COND_STREQ, (uint8_t)neg, (int16_t)lsv, rsv, 0);
	    return;
	}
    }

    case COND_EQ:
    case COND_NE:
    case COND_LT:
    case COND_GT:
    case COND_LE:
    case COND_GE: {
	const char *r1 = fj_wc_rawstr(c->eprog, (*pc_p)[0], sbuf1, &tok1);
	const char *r2 = fj_wc_rawstr(c->eprog, (*pc_p)[1], sbuf2, &tok2);
	*pc_p += 2;
	fj_compile_math_str(c, r1);
	fj_compile_math_str(c, r2);
	{
	    static const uint8_t cmap[] = {
		FOP_CMP_EQ, FOP_CMP_NE, FOP_CMP_LT, FOP_CMP_GT, FOP_CMP_LE, FOP_CMP_GE
	    };
	    fj_emit(c, cmap[ctype - COND_EQ], 0, 0, 0, 0);
	    fj_emit(c, FOP_SET_STATUS_POP, 0, 0, 0, 0);
	}
	return;
    }

    default:
	fj_fail(c, "unsupported [[ cond ]]");
	return;
    }
}

static void
fj_compile_simple(struct fj_comp *c, Wordcode cmdpc)
{
    wordcode code = *cmdpc++;
    int argc = (int)WC_SIMPLE_ARGC(code);
    char cbuf[4], cdec[128];
    int ctok = 0;
    size_t clen = 0;
    const char *cmd;

    if (argc == 0) {
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	return;
    }
    cmd = fj_wc_rawstr(c->eprog, cmdpc[0], cbuf, &ctok);
    if (ctok) {
	if (!fj_decode_literal(cmd, cdec, sizeof(cdec), &clen)) {
	    fj_fail(c, "tokenized command name");
	    return;
	}
	cmd = cdec;
    }

    /* : / true / false */
    if ((cmd[0] == ':' && cmd[1] == '\0') || strcmp(cmd, "true") == 0) {
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	return;
    }
    if (strcmp(cmd, "false") == 0) {
	fj_emit(c, FOP_SET_STATUS, 0, 1, 0, 0);
	return;
    }

    /* return [code] */
    if (strcmp(cmd, "return") == 0) {
	if (argc == 1) {
	    fj_emit(c, FOP_RETURN, 0, 0, 0, 0);
	    return;
	}
	if (argc == 2) {
	    char abuf[4];
	    int atok = 0;
	    const char *a1 = fj_wc_rawstr(c->eprog, cmdpc[1], abuf, &atok);
	    if (!atok && fj_is_all_digits(a1)) {
		fj_emit(c, FOP_RETURN_IMM, 0, (int16_t)atoi(a1), 0, 0);
		return;
	    }
	    if (atok && ((a1[0] == String || a1[0] == Qstring) && a1[1] == Quest && a1[2] == '\0')) {
		/* return $? */
		fj_emit(c, FOP_RETURN, 0, 0, 0, 0);
		return;
	    }
	    fj_compile_math_str(c, a1);
	    fj_emit(c, FOP_RETURN, 0, 1, 0, 0);
	    return;
	}
	fj_fail(c, "return with >1 arg");
	return;
    }

    /* break / continue */
    if (strcmp(cmd, "break") == 0 || strcmp(cmd, "continue") == 0) {
	int is_cont = (cmd[0] == 'c');
	int lvl = 1;
	if (argc > 2) { fj_fail(c, "break/continue >1 arg"); return; }
	if (argc == 2) {
	    char abuf[4];
	    int atok = 0;
	    const char *a1 = fj_wc_rawstr(c->eprog, cmdpc[1], abuf, &atok);
	    if (atok || !fj_is_all_digits(a1)) { fj_fail(c, "dynamic break/continue level"); return; }
	    lvl = atoi(a1);
	}
	if (lvl < 1 || lvl > c->loop_depth) { fj_fail(c, "break/continue outside loop"); return; }
	{
	    struct fj_loop_ctx *lc = &c->loops[c->loop_depth - lvl];
	    fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	    fj_emit(c, FOP_JMP, 0, (int16_t)(is_cont ? lc->cont_lbl : lc->break_lbl), 0, 0);
	    return;
	}
    }

    /* shift [n] */
    if (strcmp(cmd, "shift") == 0) {
	int n = 1;
	if (argc > 2) { fj_fail(c, "shift with >1 arg"); return; }
	if (argc == 2) {
	    char abuf[4];
	    int atok = 0;
	    const char *a1 = fj_wc_rawstr(c->eprog, cmdpc[1], abuf, &atok);
	    if (atok || !fj_is_all_digits(a1)) { fj_fail(c, "non-const shift"); return; }
	    n = atoi(a1);
	}
	fj_emit(c, FOP_SHIFT, 0, (int16_t)n, 0, 0);
	return;
    }

    /* emulate -L zsh [-o no_multibyte|-o nomultibyte] */
    if (strcmp(cmd, "emulate") == 0) {
	int i = 1, has_L = 0, has_zsh = 0;
	while (i < argc) {
	    char abuf[4], adec[64];
	    int atok = 0;
	    size_t al = 0;
	    const char *ar = fj_wc_rawstr(c->eprog, cmdpc[i++], abuf, &atok);
	    const char *a = ar;
	    if (atok) {
		if (!fj_decode_literal(ar, adec, sizeof(adec), &al)) {
		    fj_fail(c, "tokenized emulate");
		    return;
		}
		a = adec;
	    }
	    if (strcmp(a, "-L") == 0) has_L = 1;
	    else if (strcmp(a, "zsh") == 0) has_zsh = 1;
	    else if (strcmp(a, "-o") == 0 && i < argc) {
		char obuf[4], odec[64];
		int otok = 0;
		size_t ol = 0;
		const char *oraw = fj_wc_rawstr(c->eprog, cmdpc[i++], obuf, &otok);
		const char *o = oraw;
		if (otok) {
		    if (!fj_decode_literal(oraw, odec, sizeof(odec), &ol)) {
			fj_fail(c, "tokenized emulate -o");
			return;
		    }
		    o = odec;
		}
		if (strcmp(o, "no_multibyte") == 0 || strcmp(o, "nomultibyte") == 0) {
		    c->cur_nomb = 1;
		    c->fn->opt_nomultibyte = 1;
		    fj_emit(c, FOP_SET_NOMB, 0, 1, 0, 0);
		} else if (strcmp(o, "extendedglob") == 0 || strcmp(o, "extended_glob") == 0) {
		    c->cur_extglob = 1;
		    c->fn->opt_extendedglob = 1;
		} else { fj_fail(c, "unsupported emulate -o"); return; }
	    } else { fj_fail(c, "unsupported emulate arg"); return; }
	}
	if (!has_L || !has_zsh) { fj_fail(c, "non-local emulate"); return; }
	c->fn->opt_emulate_zsh = 1;
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	return;
    }

    /* setopt [localoptions] [nomultibyte|multibyte|extendedglob|noerrexit] */
    if (strcmp(cmd, "setopt") == 0) {
	int i, has_local_opt = c->fn->opt_emulate_zsh ? 1 : 0;
	for (i = 1; i < argc; i++) {
	    char abuf[4], adec[64];
	    int atok = 0;
	    size_t al = 0;
	    const char *ar = fj_wc_rawstr(c->eprog, cmdpc[i], abuf, &atok);
	    const char *a = ar;
	    if (atok) {
		if (!fj_decode_literal(ar, adec, sizeof(adec), &al)) {
		    fj_fail(c, "tokenized setopt");
		    return;
		}
		a = adec;
	    }
	    if (strcmp(a, "localoptions") == 0 || strcmp(a, "local_options") == 0)
		has_local_opt = 1;
	}
	if (!has_local_opt) {
	    fj_fail(c, "non-local setopt");
	    return;
	}
	c->fn->opt_emulate_zsh = 1;
	for (i = 1; i < argc; i++) {
	    char abuf[4], adec[64];
	    int atok = 0;
	    size_t al = 0;
	    const char *ar = fj_wc_rawstr(c->eprog, cmdpc[i], abuf, &atok);
	    const char *a = ar;
	    if (atok) {
		if (!fj_decode_literal(ar, adec, sizeof(adec), &al)) {
		    fj_fail(c, "tokenized setopt");
		    return;
		}
		a = adec;
	    }
	    if (strcmp(a, "localoptions") == 0 || strcmp(a, "local_options") == 0) {
		/* already enabled */
	    } else if (strcmp(a, "nomultibyte") == 0 || strcmp(a, "no_multibyte") == 0) {
		c->cur_nomb = 1;
		fj_emit(c, FOP_SET_NOMB, 0, 1, 0, 0);
	    } else if (strcmp(a, "multibyte") == 0) {
		c->cur_nomb = 0;
		fj_emit(c, FOP_SET_NOMB, 0, 0, 0, 0);
	    } else if (strcmp(a, "extendedglob") == 0 || strcmp(a, "extended_glob") == 0) {
		c->cur_extglob = 1;
		c->fn->opt_extendedglob = 1;
	    } else if (strcmp(a, "noerrexit") == 0 || strcmp(a, "no_errexit") == 0) {
		c->fn->opt_noerrexit = 1;
	    } else { fj_fail(c, "unsupported setopt"); return; }
	}
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	return;
    }

    /* Fast printf -v var '%d' "'$char"  and  printf -v var '%%%02X' "$byte" */
    if (strcmp(cmd, "printf") == 0 && argc == 5) {
	char b1[4], b2[4], b3[4], b4[4], d1[16];
	int t1 = 0, t2 = 0, t3 = 0, t4 = 0;
	size_t l1 = 0;
	const char *a1 = fj_wc_rawstr(c->eprog, cmdpc[1], b1, &t1);
	const char *a2 = fj_wc_rawstr(c->eprog, cmdpc[2], b2, &t2);
	const char *a3 = fj_wc_rawstr(c->eprog, cmdpc[3], b3, &t3);
	const char *a4 = fj_wc_rawstr(c->eprog, cmdpc[4], b4, &t4);
	char fmt[32];
	size_t flen = 0;
	if (fj_decode_literal(a1, d1, sizeof(d1), &l1) && strcmp(d1, "-v") == 0 && !t2 &&
	    fj_decode_literal(a3, fmt, sizeof(fmt), &flen)) {
	    int li = fj_find_local(c, a2, strlen(a2));
	    int dslot = -1, dkind = 2;
	    if (li >= 0) {
		if (c->locals[li].kind == LK_INT) { dslot = c->locals[li].slot; dkind = 0; }
		else if (c->locals[li].kind == LK_STR) { dslot = c->locals[li].slot; dkind = 1; }
	    } else {
		dslot = fj_intern_gpm(c, a2, strlen(a2));
		dkind = 2;
	    }
	    if (dslot >= 0 && strcmp(fmt, "%d") == 0) {
		/* Expect "'$char" -> Dnull '\'' <var> Dnull */
		const char *p = a4;
		if (*p == Dnull) p++;
		if (*p == '\'') {
		    char inner[128];
		    size_t il = strlen(p + 1);
		    if (il > 0 && il < sizeof(inner)) {
			memcpy(inner, p + 1, il + 1);
			if (a4[0] == Dnull && inner[il - 1] == Dnull)
			    inner[il - 1] = '\0';
			int sv = fj_compile_sval(c, inner, 1);
			if (sv >= 0) {
			    fj_emit(c, FOP_PRINTF_ORD, (uint8_t)dkind,
				    (int16_t)dslot, sv, 0);
			    return;
			}
		    }
		}
	    } else if (dslot >= 0 && strcmp(fmt, "%%%02X") == 0 && dkind != 0) {
		int sv = fj_compile_sval(c, a4, t4);
		if (sv >= 0) {
		    fj_emit(c, FOP_PRINTF_PCTHEX, (uint8_t)dkind,
			    (int16_t)dslot, sv, 0);
		    return;
		}
	    }
	}
	fj_fail(c, "unsupported printf");
	return;
    }

    /* Direct shell function call (must exist in shfunctab & not be builtin/alias!) */
    {
	HashNode hn = shfunctab->getnode(shfunctab, cmd);
	if (!hn || (hn->flags & DISABLED) || (argc - 1) > FJ_MAX_CALL_ARGS) {
	    fj_fail(c, "unknown or non-shfunc cmd");
	    return;
	}
	if (c->ncallsites >= FJ_MAX_CALLSITES) { fj_fail(c, "too many callsites"); return; }
	{
	    int cs_idx = c->ncallsites++;
	    struct fj_callsite *cs = &c->callsites[cs_idx];
	    int i;
	    memset(cs, 0, sizeof(*cs));
	    cs->nlen = strlen(cmd);
	    cs->name = (char *)malloc(cs->nlen + 1);
	    memcpy(cs->name, cmd, cs->nlen + 1);
	    cs->hv = fj_hash_str(cmd, cs->nlen);
	    cs->nargs = argc - 1;
	    cs->nlocals_live = c->nlocals;
	    for (i = 0; i < cs->nargs; i++) {
		char abuf[4];
		int atok = 0;
		const char *araw = fj_wc_rawstr(c->eprog, cmdpc[i + 1], abuf, &atok);
		int sv = fj_compile_sval(c, araw, atok);
		if (sv < 0) { fj_fail(c, "unsupported call arg"); return; }
		cs->arg_svals[i] = (int16_t)sv;
	    }
	    c->fn->has_calls = 1;
	    fj_emit(c, FOP_CALL_DIRECT, 0, (int16_t)cs_idx, 0, 0);
	    return;
	}
    }
}

static void
fj_compile_if(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode head = *(*pc_p)++;
    Wordcode end = *pc_p + WC_IF_SKIP(head);
    int end_lbl = fj_new_lbl(c);
    int has_else = 0;

    while (*pc_p < end && !c->failed) {
	wordcode bc = *(*pc_p)++;
	int btype = WC_IF_TYPE(bc);
	Wordcode next = *pc_p + WC_IF_SKIP(bc);

	if (btype == WC_IF_ELSE) {
	    struct fj_comp_mark mark;
	    int bi;
	    fj_comp_save(c, &mark);
	    has_else = 1;
	    Wordcode bpc = *pc_p;
	    c->branch_depth++;
	    fj_compile_list(c, &bpc, next, 0);
	    c->branch_depth--;
	    if (c->failed) {
		/* Cold else-branch fallback! */
		if (fj_debug())
		    fprintf(stderr, "  [fjit-cold] %s else: %s\n",
			    c->fn->fname, c->reject_reason ? c->reject_reason : "?");
		c->failed = 0;
		c->reject_reason = NULL;
		fj_comp_restore(c, &mark);
		fj_emit_cold_block(c, *pc_p, NULL, next, 1, 0);
	    } else {
		for (bi = mark.nlocals; bi < c->nlocals; bi++)
		    c->locals[bi].cond_ended = 1;
	    }
	    *pc_p = next;
	    break;
	}
	if (btype == WC_IF_IF || btype == WC_IF_ELIF) {
	    int next_lbl = fj_new_lbl(c);
	    Wordcode cond_pc = *pc_p;
	    c->branch_depth++;
	    fj_compile_list(c, &cond_pc, next, 0);
	    c->branch_depth--;
	    if (c->failed) return;
	    fj_emit(c, FOP_JSTATUS_NZ, 0, (int16_t)next_lbl, 0, 0);
	    {
		struct fj_comp_mark mark;
		int bi;
		fj_comp_save(c, &mark);
		Wordcode body_pc = cond_pc;
		c->branch_depth++;
		fj_compile_list(c, &body_pc, next, 0);
		c->branch_depth--;
		if (c->failed) {
		    /* Cold then-branch fallback! */
		    if (fj_debug())
			fprintf(stderr, "  [fjit-cold] %s if/elif: %s\n",
				c->fn->fname, c->reject_reason ? c->reject_reason : "?");
		    c->failed = 0;
		    c->reject_reason = NULL;
		    fj_comp_restore(c, &mark);
		    fj_emit_cold_block(c, cond_pc, NULL, next, 1, 0);
		} else {
		    for (bi = mark.nlocals; bi < c->nlocals; bi++)
			c->locals[bi].cond_ended = 1;
		}
	    }
	    fj_emit(c, FOP_JMP, 0, (int16_t)end_lbl, 0, 0);
	    fj_emit_lbl(c, next_lbl);
	    *pc_p = next;
	} else {
	    fj_fail(c, "bad WC_IF subtype");
	    return;
	}
    }
    if (!has_else)
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
    fj_emit_lbl(c, end_lbl);
    *pc_p = end;
}

static void
fj_compile_case(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode head = *(*pc_p)++;
    Wordcode end = *pc_p + WC_CASE_SKIP(head);
    char wbuf[4];
    int wtok = 0;
    const char *wraw = fj_wc_rawstr(c->eprog, *(*pc_p)++, wbuf, &wtok);
    int wsv = fj_compile_sval(c, wraw, wtok);
    int end_lbl = fj_new_lbl(c);

    if (wsv < 0) { fj_fail(c, "unsupported case subject"); return; }
    fj_emit(c, FOP_CASE_EVAL, 0, (int16_t)wsv, 0, 0);

    while (*pc_p < end && !c->failed) {
	wordcode bc = *(*pc_p)++;
	int btype = WC_CASE_TYPE(bc);
	Wordcode next = *pc_p + WC_CASE_SKIP(bc);
	int nalts = (int)*(*pc_p)++;
	int body_lbl = fj_new_lbl(c);
	int skip_lbl = fj_new_lbl(c);
	int k, is_wildcard = 0;

	if (btype != WC_CASE_OR) { fj_fail(c, "unsupported ;& or ;| in case"); return; }
	for (k = 0; k < nalts; k++) {
	    char pbuf[4];
	    int ptok = 0;
	    const char *praw = fj_wc_rawstr(c->eprog, (*pc_p)[0], pbuf, &ptok);
	    *pc_p += 2; /* pat + patno */
	    if (is_wildcard) continue;
	    if (!ptok) {
		int li = fj_intern_lit(c, praw, strlen(praw));
		fj_emit(c, FOP_CASE_MATCH_LIT, 0, (int16_t)li, body_lbl, 0);
	    } else {
		char lbuf[128];
		size_t ll = 0;
		struct fj_bmap bm;
		if (praw[0] == Star && praw[1] == '\0') {
		    is_wildcard = 1;
		    fj_emit(c, FOP_JMP, 0, (int16_t)body_lbl, 0, 0);
		} else if (fj_decode_literal(praw, lbuf, sizeof(lbuf), &ll)) {
		    int li = fj_intern_lit(c, lbuf, ll);
		    fj_emit(c, FOP_CASE_MATCH_LIT, 0, (int16_t)li, body_lbl, 0);
		} else if (fj_parse_pattern(c, praw, &bm)) {
		    int bmi = fj_intern_bmap(c, &bm);
		    fj_emit(c, FOP_CASE_MATCH_BMAP, 0, (int16_t)bmi, body_lbl, 0);
		} else {
		    fj_fail(c, "unsupported case pattern");
		    return;
		}
	    }
	}
	if (!is_wildcard)
	    fj_emit(c, FOP_JMP, 0, (int16_t)skip_lbl, 0, 0);
	fj_emit_lbl(c, body_lbl);
	{
	    struct fj_comp_mark mark;
	    int bi;
	    fj_comp_save(c, &mark);
	    Wordcode bpc = *pc_p;
	    c->branch_depth++;
	    fj_compile_list(c, &bpc, next, 0);
	    c->branch_depth--;
	    if (c->failed) {
		/* Cold case-branch fallback! */
		if (fj_debug())
		    fprintf(stderr, "  [fjit-cold] %s case: %s\n",
			    c->fn->fname, c->reject_reason ? c->reject_reason : "?");
		c->failed = 0;
		c->reject_reason = NULL;
		fj_comp_restore(c, &mark);
		fj_emit_cold_block(c, *pc_p, NULL, next, 1, 0);
	    } else {
		for (bi = mark.nlocals; bi < c->nlocals; bi++)
		    c->locals[bi].cond_ended = 1;
	    }
	}
	fj_emit(c, FOP_JMP, 0, (int16_t)end_lbl, 0, 0);
	fj_emit_lbl(c, skip_lbl);
	*pc_p = next;
    }
    fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
    fj_emit_lbl(c, end_lbl);
    *pc_p = end;
}

static int
fj_for_var_spec(struct fj_comp *c, const char *name, size_t nlen)
{
    int li = fj_find_local(c, name, nlen);
    if (li >= 0) {
	if (c->locals[li].kind == LK_ARR) return -1;
	return ((int)c->locals[li].kind << 8) | (int)c->locals[li].slot;
    }
    {
	int gi = fj_intern_gpm(c, name, nlen);
	if (gi < 0) return -1;
	c->gpm_meta[gi].is_written = 1;
	return (3 << 8) | gi;
    }
}

static void
fj_compile_for(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode code = *(*pc_p)++;
    Wordcode end = *pc_p + WC_FOR_SKIP(code);
    int ftype = WC_FOR_TYPE(code);
    int cond_lbl = fj_new_lbl(c);
    int cont_lbl = fj_new_lbl(c);
    int end_lbl = fj_new_lbl(c);

    if (c->loop_depth >= 16) { fj_fail(c, "loop nesting > 16"); return; }

    if (ftype == WC_FOR_COND) {
	char b1[4], b2[4], b3[4];
	int t1 = 0, t2 = 0, t3 = 0;
	const char *init_s = fj_wc_rawstr(c->eprog, (*pc_p)[0], b1, &t1);
	const char *cond_s = fj_wc_rawstr(c->eprog, (*pc_p)[1], b2, &t2);
	const char *adv_s  = fj_wc_rawstr(c->eprog, (*pc_p)[2], b3, &t3);
	*pc_p += 3;

	if (*init_s) {
	    fj_compile_math_str(c, init_s);
	    fj_emit(c, FOP_POP, 0, 0, 0, 0);
	}
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	fj_emit_lbl(c, cond_lbl);
	if (*cond_s) {
	    fj_compile_math_str(c, cond_s);
	    fj_emit(c, FOP_JZ, 0, (int16_t)end_lbl, 0, 0);
	}
	c->loops[c->loop_depth].break_lbl = end_lbl;
	c->loops[c->loop_depth].cont_lbl = cont_lbl;
	c->loop_depth++;
	fj_compile_list(c, pc_p, end, 0);
	c->loop_depth--;
	fj_emit_lbl(c, cont_lbl);
	if (*adv_s) {
	    fj_compile_math_str(c, adv_s);
	    fj_emit(c, FOP_POP, 0, 0, 0, 0);
	}
	fj_emit(c, FOP_BACKEDGE, 0, (int16_t)cond_lbl, 0, 0);
	fj_emit_lbl(c, end_lbl);
	*pc_p = end;
	return;
    }

    /* WC_FOR_PPARAM or WC_FOR_LIST */
    {
	int nvars = (int)*(*pc_p)++;
	int spec1 = -1, spec2 = -1, it_slot;
	int ikind = 0, src_slot = 0;
	char vb1[4], vb2[4];
	int vt1 = 0, vt2 = 0;
	const char *vn1, *vn2;

	if (nvars < 1 || nvars > 2 || c->niters >= FJ_MAX_ITERS) {
	    fj_fail(c, "for nvars/iters limit");
	    return;
	}
	vn1 = fj_wc_rawstr(c->eprog, *(*pc_p)++, vb1, &vt1);
	if (vt1) { fj_fail(c, "tokenized for var"); return; }
	spec1 = fj_for_var_spec(c, vn1, strlen(vn1));
	if (spec1 < 0) { fj_fail(c, "bad for var 1"); return; }
	if (nvars == 2) {
	    vn2 = fj_wc_rawstr(c->eprog, *(*pc_p)++, vb2, &vt2);
	    if (vt2) { fj_fail(c, "tokenized for var 2"); return; }
	    spec2 = fj_for_var_spec(c, vn2, strlen(vn2));
	    if (spec2 < 0) { fj_fail(c, "bad for var 2"); return; }
	}

	if (ftype == WC_FOR_PPARAM) {
	    ikind = 0;
	    src_slot = 0;
	} else {
	    int nargs = (int)*(*pc_p)++;
	    if (nargs == 1) {
		char ab[4];
		int at = 0;
		const char *ar = fj_wc_rawstr(c->eprog, (*pc_p)[0], ab, &at);
		/* Check "$@" or "${arr[@]}" */
		if (at && ar[0] == Dnull && ar[1] == Qstring && ar[2] == '@' &&
		    ar[3] == Dnull && ar[4] == '\0') {
		    (*pc_p)++;
		    ikind = 0;
		    src_slot = 0;
		    goto iter_ready;
		}
		if (at && ar[0] == Dnull && ar[1] == Qstring && ar[2] == Inbrace &&
		    fj_is_ident_start((unsigned char)ar[3])) {
		    const char *p = ar + 3;
		    while (fj_is_ident_char((unsigned char)*p)) p++;
		    if ((*p == Inbrack || *p == '[') && p[1] == '@' &&
			(p[2] == Outbrack || p[2] == ']') &&
			p[3] == Outbrace && p[4] == Dnull && p[5] == '\0') {
			size_t al = (size_t)(p - (ar + 3));
			int li = fj_find_local(c, ar + 3, al);
			(*pc_p)++;
			if (li >= 0 && c->locals[li].kind == LK_ARR) {
			    ikind = 1;
			    src_slot = c->locals[li].slot;
			    goto iter_ready;
			} else if (li < 0) {
			    int gi = fj_intern_gpm(c, ar + 3, al);
			    if (gi < 0) return;
			    ikind = 2;
			    src_slot = gi;
			    goto iter_ready;
			}
			fj_fail(c, "for over non-array local");
			return;
		    }
		}
	    }
	    /* Fixed list of items: `for next in $((idx-1)) $((idx+1)) ...` */
	    if (nargs > FJ_MAX_FOR_LIST || c->nforlists >= 16) {
		fj_fail(c, "for list too large");
		return;
	    }
	    {
		int fl_idx = c->nforlists++;
		int k;
		c->forlists[fl_idx].nitems = nargs;
		for (k = 0; k < nargs; k++) {
		    char ab[4];
		    int at = 0;
		    const char *ar = fj_wc_rawstr(c->eprog, *(*pc_p)++, ab, &at);
		    int sv = fj_compile_sval(c, ar, at);
		    if (sv < 0) { fj_fail(c, "unsupported for list item"); return; }
		    c->forlists[fl_idx].items[k] = (int16_t)sv;
		}
		ikind = 3;
		src_slot = fl_idx;
	    }
	}

    iter_ready:
	it_slot = c->niters++;
	fj_emit(c, FOP_FOR_ITER_INIT, (uint8_t)ikind, (int16_t)it_slot, src_slot, 0);
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	fj_emit_lbl(c, cond_lbl);
	fj_emit(c, FOP_FOR_ITER_NEXT, 0, (int16_t)it_slot, end_lbl,
		((int64_t)(uint32_t)spec1) | (((int64_t)(int32_t)spec2) << 32));
	c->loops[c->loop_depth].break_lbl = end_lbl;
	c->loops[c->loop_depth].cont_lbl = cont_lbl;
	c->loop_depth++;
	fj_compile_list(c, pc_p, end, 0);
	c->loop_depth--;
	fj_emit_lbl(c, cont_lbl);
	fj_emit(c, FOP_BACKEDGE, 0, (int16_t)cond_lbl, 0, 0);
	fj_emit_lbl(c, end_lbl);
	*pc_p = end;
    }
}

static void
fj_compile_while(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode code = *(*pc_p)++;
    Wordcode end = *pc_p + WC_WHILE_SKIP(code);
    int is_until = (WC_WHILE_TYPE(code) == WC_WHILE_UNTIL);
    int cond_lbl = fj_new_lbl(c);
    int end_lbl = fj_new_lbl(c);

    if (c->loop_depth >= 16) { fj_fail(c, "loop nesting > 16"); return; }

    /* Save oldval? In Zsh, while exits with status of last body iter (0 if 0 iters).
     * We maintain a scratch local int for oldval? Even cleaner: on condition exit,
     * jump to exit_lbl that restores status 0 if never entered, or keep lastval before cond!
     * For simplicity & exactness, use a tint slot for oldval! */
    int oldval_tint = fj_alloc_tint(c);
    fj_emit(c, FOP_PUSH_I, 0, 0, 0, 0);
    fj_emit(c, FOP_STORE_TINT, 0, (int16_t)oldval_tint, 0, 0);

    fj_emit_lbl(c, cond_lbl);
    fj_compile_list(c, pc_p, end, 0);
    if (c->failed) return;
    fj_emit(c, is_until ? FOP_JSTATUS_Z : FOP_JSTATUS_NZ, 0, (int16_t)end_lbl, 0, 0);

    c->loops[c->loop_depth].break_lbl = end_lbl;
    c->loops[c->loop_depth].cont_lbl = cond_lbl;
    c->loop_depth++;
    fj_compile_list(c, pc_p, end, 0);
    c->loop_depth--;
    fj_emit(c, FOP_BACKEDGE, 0, (int16_t)cond_lbl, 0, 0);
    fj_emit_lbl(c, end_lbl);
    /* Normal loop exit leaves status 0 when condition failed */
    fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
    *pc_p = end;
    (void)oldval_tint;
}

static void
fj_compile_repeat(struct fj_comp *c, Wordcode *pc_p)
{
    wordcode code = *(*pc_p)++;
    Wordcode end = *pc_p + WC_REPEAT_SKIP(code);
    char nbuf[4];
    int ntok = 0;
    const char *nraw = fj_wc_rawstr(c->eprog, *(*pc_p)++, nbuf, &ntok);
    int cnt_slot;
    int cond_lbl = fj_new_lbl(c);
    int cont_lbl = fj_new_lbl(c);
    int end_lbl = fj_new_lbl(c);

    if (c->loop_depth >= 16 || c->nints >= FJ_MAX_INTS) {
	fj_fail(c, "repeat limit");
	return;
    }
    cnt_slot = c->nints++;
    fj_compile_math_str(c, nraw);
    fj_emit(c, FOP_STORE_LINT, 0, (int16_t)cnt_slot, 0, 0);
    fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
    fj_emit_lbl(c, cond_lbl);
    fj_emit(c, FOP_LOAD_LINT, 0, (int16_t)cnt_slot, 0, 0);
    fj_emit(c, FOP_PUSH_I, 0, 0, 0, 0);
    fj_emit(c, FOP_CMP_GT, 0, 0, 0, 0);
    fj_emit(c, FOP_JZ, 0, (int16_t)end_lbl, 0, 0);
    fj_emit(c, FOP_INC_LINT, 0, (int16_t)cnt_slot, -1, 0);

    c->loops[c->loop_depth].break_lbl = end_lbl;
    c->loops[c->loop_depth].cont_lbl = cont_lbl;
    c->loop_depth++;
    fj_compile_list(c, pc_p, end, 0);
    c->loop_depth--;
    fj_emit_lbl(c, cont_lbl);
    fj_emit(c, FOP_BACKEDGE, 0, (int16_t)cond_lbl, 0, 0);
    fj_emit_lbl(c, end_lbl);
    *pc_p = end;
}

static void
fj_compile_cmd_core(struct fj_comp *c, Wordcode *pc_p, Wordcode next)
{
    wordcode code = **pc_p;
    unsigned ct = wc_code(code);

    if (ct == WC_REDIR) { fj_fail(c, "redirection"); return; }

    if (ct == WC_ASSIGN) {
	while (*pc_p < next && wc_code(**pc_p) == WC_ASSIGN) {
	    fj_compile_one_assign(c, pc_p);
	    if (c->failed) return;
	}
	/* If followed by WC_SIMPLE(0) (pure assignment in pipeline), consume it */
	if (*pc_p < next && wc_code(**pc_p) == WC_SIMPLE &&
	    WC_SIMPLE_ARGC(**pc_p) == 0)
	    (*pc_p)++;
	else if (*pc_p < next && wc_code(**pc_p) != WC_END) {
	    fj_fail(c, "env assign before command");
	    return;
	}
	fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	return;
    }

    if (ct == WC_TYPESET) {
	fj_compile_typeset(c, *pc_p);
	*pc_p = next;
	return;
    }

    if (ct == WC_SIMPLE) {
	fj_compile_simple(c, *pc_p);
	*pc_p = next;
	return;
    }

    if (ct == WC_ARITH) {
	char abuf[4];
	int atok = 0;
	const char *astr;
	(*pc_p)++;
	astr = fj_wc_rawstr(c->eprog, *(*pc_p)++, abuf, &atok);
	fj_compile_math_str(c, astr);
	fj_emit(c, FOP_SET_STATUS_POP, 0, 0, 0, 0);
	return;
    }

    if (ct == WC_COND) {
	fj_compile_cond(c, pc_p);
	return;
    }

    if (ct == WC_IF) {
	fj_compile_if(c, pc_p);
	return;
    }

    if (ct == WC_CASE) {
	fj_compile_case(c, pc_p);
	return;
    }

    if (ct == WC_FOR) {
	fj_compile_for(c, pc_p);
	return;
    }

    if (ct == WC_WHILE) {
	fj_compile_while(c, pc_p);
	return;
    }

    if (ct == WC_REPEAT) {
	fj_compile_repeat(c, pc_p);
	return;
    }

    if (ct == WC_CURSH) {
	wordcode ch = *(*pc_p)++;
	Wordcode cend = *pc_p + WC_CURSH_SKIP(ch);
	struct fj_comp_mark mark;
	fj_comp_save(c, &mark);
	Wordcode bpc = *pc_p + 1; /* skip extra word reserved for try/always (execcursh) */
	fj_compile_list(c, &bpc, cend, 0);
	if (c->failed) {
	    /* Cold `{ ... }` error handler fallback (e.g. `{ _zjson_fail ...; return 2; }`)! */
	    c->failed = 0;
	    c->reject_reason = NULL;
	    fj_comp_restore(c, &mark);
	    fj_emit_cold_block(c, *pc_p + 1, NULL, cend, 1, 0);
	}
	*pc_p = cend;
	return;
    }

    fj_fail(c, "unsupported wordcode stmt");
}

static void
fj_compile_sublist_item(struct fj_comp *c, wordcode sc, Wordcode start, Wordcode next)
{
    Wordcode p = start;
    if (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_COPROC) { fj_fail(c, "coproc"); return; }
    if (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_SIMPLE) {
	p++; /* skip lineno */
	fj_compile_cmd_core(c, &p, next);
    } else {
	wordcode pcode = *p++;
	if (wc_code(pcode) != WC_PIPE || WC_PIPE_TYPE(pcode) != WC_PIPE_END) {
	    fj_fail(c, "pipeline");
	    return;
	}
	fj_compile_cmd_core(c, &p, next);
    }
    if (!c->failed && (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_NOT))
	fj_emit(c, FOP_NOT_STATUS, 0, 0, 0, 0);
}

static void
fj_compile_list(struct fj_comp *c, Wordcode *pc_p, Wordcode limit, int allow_tail_cold)
{
    int compiled_real_stmts = 0;

    while (*pc_p < limit && !c->failed) {
	Wordcode item_start = *pc_p;
	wordcode lcode = *(*pc_p)++;
	int ltype;
	Wordcode item_next;

	if (wc_code(lcode) != WC_LIST) {
	    (*pc_p)--;
	    break;
	}
	ltype = WC_LIST_TYPE(lcode);
	if (ltype & (Z_ASYNC | Z_DISOWN)) { fj_fail(c, "async list"); return; }

	item_next = fj_next_list_item(item_start);
	struct fj_comp_mark list_mark;
	fj_comp_save(c, &list_mark);

	if (ltype & Z_SIMPLE) {
	    Wordcode p = *pc_p + 1; /* skip lineno */
	    fj_compile_cmd_core(c, &p, item_next);
	    *pc_p = item_next;
	} else {
	    /* Collect all WC_SUBLIST items in this list entry for exact && / || */
	    struct {
		wordcode sc;
		Wordcode body;
		Wordcode next;
		int lbl;
	    } subs[32];
	    int nsubs = 0, i;
	    Wordcode p = *pc_p;
	    while (p < item_next && wc_code(*p) == WC_SUBLIST) {
		wordcode sc = *p++;
		Wordcode sn = p + WC_SUBLIST_SKIP(sc);
		if (nsubs >= 32) { fj_fail(c, "too many sublists"); return; }
		subs[nsubs].sc = sc;
		subs[nsubs].body = p;
		subs[nsubs].next = sn;
		subs[nsubs].lbl = fj_new_lbl(c);
		nsubs++;
		p = sn;
		if (WC_SUBLIST_TYPE(sc) == WC_SUBLIST_END)
		    break;
	    }
	    *pc_p = item_next;
	    if (nsubs == 0) {
		fj_emit(c, FOP_SET_STATUS, 0, 0, 0, 0);
	    } else {
		int end_lbl = fj_new_lbl(c);
		for (i = 0; i < nsubs && !c->failed; i++) {
		    int stype = WC_SUBLIST_TYPE(subs[i].sc);
		    fj_emit_lbl(c, subs[i].lbl);
		    /* If this is the RHS of `&&` or `||` and fails to compile,
		     * allow cold fallback ONLY for `WC_CURSH` (handled above) or
		     * whole tail-RHS if it's the final item in the sublist! */
		    int sub_save = c->nins;
		    if (i > 0) c->branch_depth++;
		    fj_compile_sublist_item(c, subs[i].sc, subs[i].body, subs[i].next);
		    if (i > 0) c->branch_depth--;
		    if (c->failed && i > 0 && stype == WC_SUBLIST_END &&
			!(WC_SUBLIST_FLAGS(subs[i].sc) & WC_SUBLIST_NOT)) {
			/* Cold RHS of `cond && <cold>` or `cond || <cold>`! */
			c->failed = 0;
			c->reject_reason = NULL;
			c->nins = sub_save;
			/* Wait: subs[i].body is WC_PIPE or lineno, not WC_LIST;
			 * handle only when it's WC_CURSH (already done) or bail to list-level. */
			fj_fail(c, "cold rhs non-cursh");
		    }
		    if (c->failed) break;
		    if (stype == WC_SUBLIST_AND) {
			int j = i + 1;
			while (j < nsubs && WC_SUBLIST_TYPE(subs[j].sc) == WC_SUBLIST_AND)
			    j++;
			int target = (j >= nsubs || WC_SUBLIST_TYPE(subs[j].sc) == WC_SUBLIST_END ||
				      j + 1 >= nsubs) ? end_lbl : subs[j + 1].lbl;
			fj_emit(c, FOP_JSTATUS_NZ, 0, (int16_t)target, 0, 0);
		    } else if (stype == WC_SUBLIST_OR) {
			int j = i + 1;
			while (j < nsubs && WC_SUBLIST_TYPE(subs[j].sc) == WC_SUBLIST_OR)
			    j++;
			int target = (j >= nsubs || WC_SUBLIST_TYPE(subs[j].sc) == WC_SUBLIST_END ||
				      j + 1 >= nsubs) ? end_lbl : subs[j + 1].lbl;
			fj_emit(c, FOP_JSTATUS_Z, 0, (int16_t)target, 0, 0);
		    }
		}
		fj_emit_lbl(c, end_lbl);
	    }
	}

	if (c->failed) {
	    /* Top-level cold tail or cold setup-group recovery! */
	    if (allow_tail_cold && compiled_real_stmts > 0 && c->loop_depth == 0) {
		/* Check if there's a hot loop AFTER 1-4 unsupported setup statements
		 * (e.g. nav-build: `local blank=...; nav_distance=(${=blank}); while ...`,
		 * or ew-world: `landmarks=("${(@kv)home_landmarks}"); if ...; terrain=(); for ...`) */
		Wordcode peek = item_next;
		int found_later_loop = 0;
		int skip_cnt = 1;
		/* If this single statement declares NO local (not WC_TYPESET) and isn't Z_END,
		 * we can execute JUST this single statement cold and keep compiling the rest! */
		int stmt_is_typeset = 0;
		{
		    Wordcode sp;
		    for (sp = item_start; sp < item_next; sp++) {
			if (wc_code(*sp) == WC_TYPESET) { stmt_is_typeset = 1; break; }
		    }
		}
		if (!stmt_is_typeset && !(ltype & Z_END) && item_next < limit) {
		    if (fj_debug())
			fprintf(stderr, "  [fjit-cold] %s single-stmt: %s\n",
				c->fn->fname, c->reject_reason ? c->reject_reason : "?");
		    c->failed = 0;
		    c->reject_reason = NULL;
		    fj_comp_restore(c, &list_mark);
		    fj_emit_cold_block(c, item_start, item_next, item_next, 0, 0);
		    *pc_p = item_next;
		    continue;
		}
		while (peek < limit && skip_cnt < 5 && wc_code(*peek) == WC_LIST) {
		    wordcode plc = *peek;
		    Wordcode pbody = peek + 1;
		    if (WC_LIST_TYPE(plc) & Z_SIMPLE) pbody++;
		    else if (wc_code(*pbody) == WC_SUBLIST) {
			if (WC_SUBLIST_FLAGS(*pbody) & WC_SUBLIST_SIMPLE) pbody += 2;
			else pbody += 2; /* SUBLIST + PIPE */
		    }
		    if (wc_code(*pbody) == WC_WHILE || wc_code(*pbody) == WC_FOR) {
			found_later_loop = 1;
			break;
		    }
		    if (WC_LIST_TYPE(plc) & Z_END) break;
		    peek = fj_next_list_item(peek);
		    skip_cnt++;
		}
		if (fj_debug())
		    fprintf(stderr, "  [fjit-cold] %s list-tail(loop=%d): %s\n",
			    c->fn->fname, found_later_loop,
			    c->reject_reason ? c->reject_reason : "?");
		c->failed = 0;
		c->reject_reason = NULL;
		fj_comp_restore(c, &list_mark);
		if (found_later_loop) {
		    fj_emit_cold_block(c, item_start, peek, peek, 0, 0);
		    *pc_p = peek;
		    continue;
		} else {
		    /* Cold tail to end of function (e.g. _zjson_utf8_valid, _zjson_utf8_text)! */
		    fj_emit_cold_block(c, item_start, NULL, limit, 1, 1);
		    *pc_p = limit;
		    return;
		}
	    }
	    return;
	}

	compiled_real_stmts++;
	if (ltype & Z_END)
	    break;
    }
}

/* =========================================================================
 * Native x86-64 Code Generator (Super-IR -> W^X Machine Code)
 * ========================================================================= */

#define FJ_FRAME_SIZE   360 /* 56 (ret+rbp+5 pushes) + 360 = 416 (16-byte aligned!) */
#define FJ_TICK_OFF     (-48)
#define FJ_VSTK_OFF(k)  (-64 - 16 * (k))
#define FJ_MNUM_TMP0    (-320) /* 16-byte scratch mnumber for C helpers / mathfunc */
#define FJ_MNUM_TMP1    (-336)
#define FJ_MNUM_TMP2    (-352)
#define FJ_MNUM_TMP3    (-368) /* up to -384? Wait: 5 pushes=-40, 360 -> rbp-400! Plenty! */

struct fj_x64_ctx {
    struct psh_x64_buf *b;
    struct fj_func *fn;
    uint8_t stype[FJ_VSTK_DEPTH];
    int sp;
    int epilogue_lbl;
};

static inline void
fj_x_push_type(struct fj_x64_ctx *x, uint8_t t)
{
    if (x->sp >= FJ_VSTK_DEPTH) { x->b->err = 1; return; }
    x->stype[x->sp++] = t;
}

static inline uint8_t
fj_x_pop_type(struct fj_x64_ctx *x)
{
    if (x->sp <= 0) { x->b->err = 1; return VT_INT; }
    return x->stype[--x->sp];
}

/* Load a stack slot k as integer into dst_gpr (converting double if needed). */
static void
fj_x_load_as_int(struct fj_x64_ctx *x, int slot, uint8_t vt, int dst_gpr)
{
    struct psh_x64_buf *b = x->b;
    int32_t off = FJ_VSTK_OFF(slot);
    if (vt == VT_INT) {
	x_mov_rm(b, dst_gpr, R_RBP, off);
    } else if (vt == VT_FLT) {
	x_movsd_xm(b, 0, R_RBP, off);
	x_cvttsd2si_rx(b, dst_gpr, 0);
    } else {
	/* VT_NUM */
	size_t j_flt, j_done;
	x_mov32_rm(b, R_R11, R_RBP, off + FJ_MNUM_OFF_TYPE);
	x_test_ri(b, R_R11, MN_FLOAT);
	j_flt = x_jcc_rel8(b, CC_NE);
	x_mov_rm(b, dst_gpr, R_RBP, off);
	j_done = x_jmp_rel8(b);
	x_patch_rel8(b, j_flt);
	x_movsd_xm(b, 0, R_RBP, off);
	x_cvttsd2si_rx(b, dst_gpr, 0);
	x_patch_rel8(b, j_done);
    }
}

/* Load a stack slot k as double into dst_xmm (converting int if needed). */
static void
fj_x_load_as_flt(struct fj_x64_ctx *x, int slot, uint8_t vt, int dst_xmm)
{
    struct psh_x64_buf *b = x->b;
    int32_t off = FJ_VSTK_OFF(slot);
    if (vt == VT_FLT) {
	x_movsd_xm(b, dst_xmm, R_RBP, off);
    } else if (vt == VT_INT) {
	x_mov_rm(b, R_R11, R_RBP, off);
	x_cvtsi2sd_xr(b, dst_xmm, R_R11);
    } else {
	size_t j_flt, j_done;
	x_mov32_rm(b, R_R11, R_RBP, off + FJ_MNUM_OFF_TYPE);
	x_test_ri(b, R_R11, MN_FLOAT);
	j_flt = x_jcc_rel8(b, CC_NE);
	x_mov_rm(b, R_R11, R_RBP, off);
	x_cvtsi2sd_xr(b, dst_xmm, R_R11);
	j_done = x_jmp_rel8(b);
	x_patch_rel8(b, j_flt);
	x_movsd_xm(b, dst_xmm, R_RBP, off);
	x_patch_rel8(b, j_done);
    }
}

/* Ensure stack slot k has valid 16-byte mnumber tag (MN_INTEGER / MN_FLOAT) */
static void
fj_x_box_slot(struct fj_x64_ctx *x, int slot, uint8_t vt)
{
    struct psh_x64_buf *b = x->b;
    int32_t off = FJ_VSTK_OFF(slot);
    if (vt == VT_INT)
	x_mov32_mi(b, R_RBP, off + FJ_MNUM_OFF_TYPE, MN_INTEGER);
    else if (vt == VT_FLT)
	x_mov32_mi(b, R_RBP, off + FJ_MNUM_OFF_TYPE, MN_FLOAT);
}

/* Emit err_flag check -> jump to epilogue if nonzero */
static void
fj_x_check_err(struct fj_x64_ctx *x)
{
    struct psh_x64_buf *b = x->b;
    x_cmp32_mi(b, R_R12, (int32_t)offsetof(struct fj_frame, err_flag), 0);
    x_jcc_lbl(b, CC_NE, x->epilogue_lbl);
}

/* Emit pure integer binary arithmetic (a in RAX, b in RCX -> result in RAX) */
static void
fj_x_emit_int_binop(struct fj_x64_ctx *x, uint8_t op)
{
    struct psh_x64_buf *b = x->b;
    switch (op) {
    case FOP_ADD: x_alu_rr(b, 0x01, R_RAX, R_RCX); break;
    case FOP_SUB: x_alu_rr(b, 0x29, R_RAX, R_RCX); break;
    case FOP_MUL: x_imul_rr(b, R_RAX, R_RCX); break;
    case FOP_BAND: x_alu_rr(b, 0x21, R_RAX, R_RCX); break;
    case FOP_BOR:  x_alu_rr(b, 0x09, R_RAX, R_RCX); break;
    case FOP_BXOR: x_alu_rr(b, 0x31, R_RAX, R_RCX); break;
    case FOP_SHL:  x_shift_cl(b, 4, R_RAX); break;
    case FOP_SHR:  x_shift_cl(b, 7, R_RAX); break;
    case FOP_DIV:
    case FOP_MOD: {
	size_t j_nz, j_ok, j_done;
	x_test_rr(b, R_RCX, R_RCX);
	j_nz = x_jcc_rel8(b, CC_NE);
	x_mov_rr(b, R_RDI, R_R12);
	x_call_abs(b, (void *)fj_rt_divzero);
	x_jmp_lbl(b, x->epilogue_lbl);
	x_patch_rel8(b, j_nz);
	/* Guard INT64_MIN / -1 and % -1 */
	x_alu_ri(b, 7, R_RCX, -1); /* cmp rcx, -1 */
	j_ok = x_jcc_rel8(b, CC_NE);
	if (op == FOP_DIV) x_neg_r(b, R_RAX);
	else x_mov_ri(b, R_RAX, 0);
	j_done = x_jmp_rel8(b);
	x_patch_rel8(b, j_ok);
	x_cqo(b);
	x_idiv_r(b, R_RCX);
	if (op == FOP_MOD)
	    x_mov_rr(b, R_RAX, R_RDX);
	x_patch_rel8(b, j_done);
	break;
    }
    case FOP_POW:
	x_mov_rr(b, R_RDI, R_RAX);
	x_mov_rr(b, R_RSI, R_RCX);
	x_mov_rr(b, R_RDX, R_R12);
	x_call_abs(b, (void *)fj_rt_pow_i);
	fj_x_check_err(x);
	break;
    case FOP_CMP_LT: x_alu_rr(b, 0x39, R_RAX, R_RCX); x_setcc_zx(b, CC_L, R_RAX); break;
    case FOP_CMP_LE: x_alu_rr(b, 0x39, R_RAX, R_RCX); x_setcc_zx(b, CC_LE, R_RAX); break;
    case FOP_CMP_GT: x_alu_rr(b, 0x39, R_RAX, R_RCX); x_setcc_zx(b, CC_G, R_RAX); break;
    case FOP_CMP_GE: x_alu_rr(b, 0x39, R_RAX, R_RCX); x_setcc_zx(b, CC_GE, R_RAX); break;
    case FOP_CMP_EQ: x_alu_rr(b, 0x39, R_RAX, R_RCX); x_setcc_zx(b, CC_E, R_RAX); break;
    case FOP_CMP_NE: x_alu_rr(b, 0x39, R_RAX, R_RCX); x_setcc_zx(b, CC_NE, R_RAX); break;
    }
}

/* Emit SSE2 float binary op (a in XMM0, b in XMM1 -> XMM0 or RAX for CMP) */
static void
fj_x_emit_flt_binop(struct fj_x64_ctx *x, uint8_t op)
{
    struct psh_x64_buf *b = x->b;
    switch (op) {
    case FOP_ADD: x_sse_op_xx(b, 0x58, 0, 1); break;
    case FOP_SUB: x_sse_op_xx(b, 0x5c, 0, 1); break;
    case FOP_MUL: x_sse_op_xx(b, 0x59, 0, 1); break;
    case FOP_DIV: {
	size_t j_nz;
	x_xorpd_xx(b, 2, 2);
	x_ucomisd_xx(b, 1, 2);
	j_nz = x_jcc_rel8(b, CC_NE);
	/* Could be NaN (PF=1): only divzero if PF=0 && ZF=1 */
	{
	    size_t j_nan = x_jcc_rel8(b, CC_P);
	    x_mov_rr(b, R_RDI, R_R12);
	    x_call_abs(b, (void *)fj_rt_divzero);
	    x_jmp_lbl(b, x->epilogue_lbl);
	    x_patch_rel8(b, j_nan);
	}
	x_patch_rel8(b, j_nz);
	x_sse_op_xx(b, 0x5e, 0, 1);
	break;
    }
    case FOP_MOD: {
	size_t j_nz, j_nan;
	x_xorpd_xx(b, 2, 2);
	x_ucomisd_xx(b, 1, 2);
	j_nz = x_jcc_rel8(b, CC_NE);
	j_nan = x_jcc_rel8(b, CC_P);
	x_mov_rr(b, R_RDI, R_R12);
	x_call_abs(b, (void *)fj_rt_divzero);
	x_jmp_lbl(b, x->epilogue_lbl);
	x_patch_rel8(b, j_nan);
	x_patch_rel8(b, j_nz);
	x_call_abs(b, (void *)psh_math_fmod);
	break;
    }
    case FOP_POW:
	x_mov_rr(b, R_RDI, R_R12);
	x_call_abs(b, (void *)fj_rt_pow_f);
	fj_x_check_err(x);
	break;
    case FOP_CMP_GT:
	x_ucomisd_xx(b, 0, 1);
	x_setcc_zx(b, CC_A, R_RAX);
	break;
    case FOP_CMP_GE:
	x_ucomisd_xx(b, 0, 1);
	x_setcc_zx(b, CC_AE, R_RAX);
	break;
    case FOP_CMP_LT:
	/* Swap operands: b > a -> CC_A (NaN-safe!) */
	x_ucomisd_xx(b, 1, 0);
	x_setcc_zx(b, CC_A, R_RAX);
	break;
    case FOP_CMP_LE:
	x_ucomisd_xx(b, 1, 0);
	x_setcc_zx(b, CC_AE, R_RAX);
	break;
    case FOP_CMP_EQ:
	x_ucomisd_xx(b, 0, 1);
	x_setcc_zx(b, CC_E, R_RAX);
	x_setcc_zx(b, CC_NP, R_RCX);
	x_alu_rr(b, 0x21, R_RAX, R_RCX);
	break;
    case FOP_CMP_NE:
	x_ucomisd_xx(b, 0, 1);
	x_setcc_zx(b, CC_NE, R_RAX);
	x_setcc_zx(b, CC_P, R_RCX);
	x_alu_rr(b, 0x09, R_RAX, R_RCX);
	break;
    }
}

/* Emit test-nonzero on top stack value (popped): sets ZF=1 if zero, ZF=0 if nonzero! */
static void
fj_x_pop_test_nz(struct fj_x64_ctx *x)
{
    struct psh_x64_buf *b = x->b;
    uint8_t vt = fj_x_pop_type(x);
    int32_t off = FJ_VSTK_OFF(x->sp);

    if (vt == VT_INT) {
	x_mov_rm(b, R_RAX, R_RBP, off);
	x_test_rr(b, R_RAX, R_RAX);
    } else if (vt == VT_FLT) {
	x_movsd_xm(b, 0, R_RBP, off);
	x_xorpd_xx(b, 1, 1);
	x_ucomisd_xx(b, 0, 1);
	x_setcc_zx(b, CC_NE, R_RAX);
	x_setcc_zx(b, CC_P, R_RCX);
	x_alu_rr(b, 0x09, R_RAX, R_RCX);
	x_test_rr(b, R_RAX, R_RAX);
    } else {
	size_t j_flt, j_done;
	x_mov32_rm(b, R_R11, R_RBP, off + FJ_MNUM_OFF_TYPE);
	x_test_ri(b, R_R11, MN_FLOAT);
	j_flt = x_jcc_rel8(b, CC_NE);
	x_mov_rm(b, R_RAX, R_RBP, off);
	x_test_rr(b, R_RAX, R_RAX);
	x_setcc_zx(b, CC_NE, R_RAX);
	j_done = x_jmp_rel8(b);
	x_patch_rel8(b, j_flt);
	x_movsd_xm(b, 0, R_RBP, off);
	x_xorpd_xx(b, 1, 1);
	x_ucomisd_xx(b, 0, 1);
	x_setcc_zx(b, CC_NE, R_RAX);
	x_setcc_zx(b, CC_P, R_RCX);
	x_alu_rr(b, 0x09, R_RAX, R_RCX);
	x_patch_rel8(b, j_done);
	x_test_rr(b, R_RAX, R_RAX);
    }
}

static fj_entry_fn
fj_emit_x64(struct fj_comp *c, struct fj_func *fn)
{
    uint8_t *codebuf = (uint8_t *)malloc(FJ_X64_CAP);
    struct psh_x64_buf xb;
    int32_t lbl_off[FJ_MAX_LABELS + 2];
    int lbl_sp[FJ_MAX_LABELS + 2];
    uint8_t lbl_top_t[FJ_MAX_LABELS + 2];
    struct fj_x64_ctx x;
    int i, epilogue_lbl;
    fj_entry_fn published = NULL;

    if (!codebuf) return NULL;
    memset(&xb, 0, sizeof(xb));
    xb.data = codebuf;
    xb.cap = FJ_X64_CAP;
    epilogue_lbl = c->nlabels;
    for (i = 0; i <= epilogue_lbl; i++) {
	lbl_off[i] = -1;
	lbl_sp[i] = -1;
	lbl_top_t[i] = VT_NUM;
    }

    memset(&x, 0, sizeof(x));
    x.b = &xb;
    x.fn = fn;
    x.epilogue_lbl = epilogue_lbl;

    /* === Prologue (CET/IBT endbr64, 16-byte aligned frame) === */
    x_endbr64(&xb);
    x_push(&xb, R_RBP);
    x_mov_rr(&xb, R_RBP, R_RSP);
    x_push(&xb, R_RBX);
    x_push(&xb, R_R12);
    x_push(&xb, R_R13);
    x_push(&xb, R_R14);
    x_push(&xb, R_R15);
    x_alu_ri(&xb, 5, R_RSP, FJ_FRAME_SIZE); /* sub rsp, FJ_FRAME_SIZE */

    /* Pin hot frame pointers */
    x_mov_rr(&xb, R_R12, R_RDI);
    x_mov_rm(&xb, R_R13, R_R12, (int32_t)offsetof(struct fj_frame, ints));
    x_mov_rm(&xb, R_R14, R_R12, (int32_t)offsetof(struct fj_frame, flts));
    x_mov_rm(&xb, R_R15, R_R12, (int32_t)offsetof(struct fj_frame, gpms));
    x_mov_rm(&xb, R_RBX, R_R12, (int32_t)offsetof(struct fj_frame, strs));
    x_mov32_mi(&xb, R_RBP, FJ_TICK_OFF, 8192);

    /* === Main IR lowering loop === */
    for (i = 0; i < c->nins && !xb.err; i++) {
	const struct fj_ins *in = &c->ins[i];
	switch (in->op) {
	case FOP_NOP:
	    break;

	case FOP_LABEL: {
	    int lid = in->a;
	    lbl_off[lid] = (int32_t)xb.len;
	    if (lbl_sp[lid] >= 0) {
		/* Merge point from a previous forward jump */
		if (x.sp == lbl_sp[lid] && x.sp > 0) {
		    if (x.stype[x.sp - 1] != lbl_top_t[lid]) {
			/* Both sides were boxed before JMP or box fallthrough here */
			fj_x_box_slot(&x, x.sp - 1, x.stype[x.sp - 1]);
			x.stype[x.sp - 1] = VT_NUM;
		    }
		} else {
		    x.sp = lbl_sp[lid];
		    if (x.sp > 0) x.stype[x.sp - 1] = lbl_top_t[lid];
		}
	    }
	    break;
	}

	case FOP_JMP: {
	    int tgt = in->a;
	    if (x.sp > 0) {
		fj_x_box_slot(&x, x.sp - 1, x.stype[x.sp - 1]);
		x.stype[x.sp - 1] = VT_NUM;
	    }
	    if (tgt >= 0 && lbl_sp[tgt] < 0) {
		lbl_sp[tgt] = x.sp;
		if (x.sp > 0) lbl_top_t[tgt] = x.stype[x.sp - 1];
	    }
	    x_jmp_lbl(&xb, tgt);
	    break;
	}

	case FOP_BACKEDGE: {
	    size_t j_poll;
	    x_sub32_mi(&xb, R_RBP, FJ_TICK_OFF, 1);
	    j_poll = x_jcc_rel8(&xb, CC_E);
	    x_jmp_lbl(&xb, in->a);
	    x_patch_rel8(&xb, j_poll);
	    x_mov32_mi(&xb, R_RBP, FJ_TICK_OFF, 8192);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_call_abs(&xb, (void *)fj_rt_poll_intr);
	    x_test_rr(&xb, R_RAX, R_RAX);
	    x_jcc_lbl(&xb, CC_NE, epilogue_lbl);
	    x_jmp_lbl(&xb, in->a);
	    break;
	}

	case FOP_JZ:
	case FOP_JNZ: {
	    int tgt = in->a;
	    fj_x_pop_test_nz(&x);
	    if (tgt >= 0 && lbl_sp[tgt] < 0) {
		lbl_sp[tgt] = x.sp;
		if (x.sp > 0) lbl_top_t[tgt] = x.stype[x.sp - 1];
	    }
	    x_jcc_lbl(&xb, (in->op == FOP_JZ) ? CC_E : CC_NE, tgt);
	    break;
	}

	case FOP_JSTATUS_Z:
	case FOP_JSTATUS_NZ:
	    x_cmp32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, lastval), 0);
	    x_jcc_lbl(&xb, (in->op == FOP_JSTATUS_Z) ? CC_E : CC_NE, in->a);
	    break;

	case FOP_SET_STATUS:
	    x_mov32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, lastval),
		       (int32_t)in->a);
	    break;

	case FOP_SET_STATUS_POP:
	    fj_x_pop_test_nz(&x);
	    x_setcc_zx(&xb, CC_E, R_RAX); /* 0 if nonzero (true), 1 if zero (false) */
	    x_mov32_mr(&xb, R_R12, (int32_t)offsetof(struct fj_frame, lastval), R_RAX);
	    break;

	case FOP_NOT_STATUS:
	    x_cmp32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, lastval), 0);
	    x_setcc_zx(&xb, CC_E, R_RAX);
	    x_mov32_mr(&xb, R_R12, (int32_t)offsetof(struct fj_frame, lastval), R_RAX);
	    break;

	case FOP_RETURN:
	    if (in->a) {
		uint8_t vt = fj_x_pop_type(&x);
		fj_x_load_as_int(&x, x.sp, vt, R_RAX);
		x_mov32_mr(&xb, R_R12, (int32_t)offsetof(struct fj_frame, ret_val), R_RAX);
	    } else {
		x_mov32_rm(&xb, R_RAX, R_R12, (int32_t)offsetof(struct fj_frame, lastval));
		x_mov32_mr(&xb, R_R12, (int32_t)offsetof(struct fj_frame, ret_val), R_RAX);
	    }
	    x_mov32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, ret_flag), 1);
	    x_jmp_lbl(&xb, epilogue_lbl);
	    break;

	case FOP_RETURN_IMM:
	    x_mov32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, ret_val), (int32_t)in->a);
	    x_mov32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, ret_flag), 1);
	    x_jmp_lbl(&xb, epilogue_lbl);
	    break;

	case FOP_SHIFT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_shift);
	    break;

	case FOP_SET_NOMB:
	    x_mov32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, nomultibyte), (int32_t)in->a);
	    break;

	case FOP_LOCAL_LIVE: {
	    int w = ((int)in->a) >> 6;
	    int b = ((int)in->a) & 63;
	    int32_t off = (int32_t)offsetof(struct fj_frame, cond_live) + w * 8;
	    x_mov_rm(&xb, R_RAX, R_R12, off);
	    x_mov_ri(&xb, R_RCX, (int64_t)(1ULL << b));
	    x_alu_rr(&xb, 0x09, R_RAX, R_RCX);
	    x_mov_mr(&xb, R_R12, off, R_RAX);
	    break;
	}

	/* === Value Stack Push/Load/Store === */
	case FOP_PUSH_I:
	    x_mov_ri(&xb, R_RAX, in->imm);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_PUSH_F:
	    x_mov_ri(&xb, R_RAX, in->imm);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_FLT);
	    break;

	case FOP_POP:
	    (void)fj_x_pop_type(&x);
	    break;

	case FOP_DUP: {
	    uint8_t vt = (x.sp > 0) ? x.stype[x.sp - 1] : VT_INT;
	    int32_t src_off = FJ_VSTK_OFF(x.sp - 1);
	    int32_t dst_off = FJ_VSTK_OFF(x.sp);
	    x_mov_rm(&xb, R_RAX, R_RBP, src_off);
	    x_mov_mr(&xb, R_RBP, dst_off, R_RAX);
	    if (vt == VT_NUM) {
		x_mov32_rm(&xb, R_RAX, R_RBP, src_off + FJ_MNUM_OFF_TYPE);
		x_mov32_mr(&xb, R_RBP, dst_off + FJ_MNUM_OFF_TYPE, R_RAX);
	    }
	    fj_x_push_type(&x, vt);
	    break;
	}

	case FOP_LOAD_LINT:
	    x_mov_rm(&xb, R_RAX, R_R13, (int32_t)(in->a * 8));
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_STORE_LINT: {
	    uint8_t vt = fj_x_pop_type(&x);
	    fj_x_load_as_int(&x, x.sp, vt, R_RAX);
	    x_mov_mr(&xb, R_R13, (int32_t)(in->a * 8), R_RAX);
	    if (in->flags) {
		x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
		fj_x_push_type(&x, VT_INT);
	    }
	    break;
	}

	case FOP_INC_LINT: {
	    int is_post = (in->flags & 2) != 0;
	    int keep = (in->flags & 1) != 0;
	    int32_t loff = (int32_t)(in->a * 8);
	    x_mov_rm(&xb, R_RAX, R_R13, loff);
	    if (is_post && keep)
		x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    x_alu_ri(&xb, 0, R_RAX, in->b); /* add rax, delta */
	    x_mov_mr(&xb, R_R13, loff, R_RAX);
	    if (!is_post && keep)
		x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    if (keep)
		fj_x_push_type(&x, VT_INT);
	    break;
	}

	case FOP_LOAD_LFLT:
	    x_mov_rm(&xb, R_RAX, R_R14, (int32_t)(in->a * 8));
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_FLT);
	    break;

	case FOP_STORE_LFLT: {
	    uint8_t vt = fj_x_pop_type(&x);
	    fj_x_load_as_flt(&x, x.sp, vt, 0);
	    x_movsd_mx(&xb, R_R14, (int32_t)(in->a * 8), 0);
	    if (in->flags) {
		x_movsd_mx(&xb, R_RBP, FJ_VSTK_OFF(x.sp), 0);
		fj_x_push_type(&x, VT_FLT);
	    }
	    break;
	}

	case FOP_LOAD_GNUM: {
	    /* Inline fast check for PM_INTEGER (stdinteger_gsu) and PM_FFLOAT/PM_EFLOAT (stdfloat_gsu) */
	    int32_t dst_off = FJ_VSTK_OFF(x.sp);
	    size_t j_slow1, j_slow2, j_chk_flt, j_slow3, j_slow4, j_done1, j_done2;
	    x_mov_rm(&xb, R_RAX, R_R15, (int32_t)(in->a * 8)); /* pm */
	    x_test_rr(&xb, R_RAX, R_RAX);
	    j_slow1 = x_jcc_rel32(&xb, CC_E);
	    x_mov32_rm(&xb, R_RCX, R_RAX, (int32_t)offsetof(struct param, node.flags));
	    x_test_ri(&xb, R_RCX, PM_UNSET | PM_AUTOLOAD);
	    j_slow2 = x_jcc_rel32(&xb, CC_NE);
	    /* Check PM_INTEGER */
	    x_mov_rr(&xb, R_RDX, R_RCX);
	    x_alu_ri(&xb, 4, R_RDX, PM_TYPE(~0)); /* and rdx, PM_TYPE_MASK */
	    x_alu_ri(&xb, 7, R_RDX, PM_INTEGER);
	    j_chk_flt = x_jcc_rel8(&xb, CC_NE);
	    x_mov_rm(&xb, R_R8, R_RAX, (int32_t)offsetof(struct param, gsu.i));
	    x_mov_ri(&xb, R_R9, (int64_t)(uintptr_t)&stdinteger_gsu);
	    x_alu_rr(&xb, 0x39, R_R8, R_R9);
	    j_slow3 = x_jcc_rel32(&xb, CC_NE);
	    x_mov_rm(&xb, R_R8, R_RAX, (int32_t)offsetof(struct param, u.val));
	    x_mov_mr(&xb, R_RBP, dst_off, R_R8);
	    x_mov32_mi(&xb, R_RBP, dst_off + FJ_MNUM_OFF_TYPE, MN_INTEGER);
	    j_done1 = x_jmp_rel32(&xb);

	    /* Check PM_FFLOAT / PM_EFLOAT */
	    x_patch_rel8(&xb, j_chk_flt);
	    x_test_ri(&xb, R_RDX, PM_FFLOAT | PM_EFLOAT);
	    j_slow4 = x_jcc_rel32(&xb, CC_E);
	    x_mov_rm(&xb, R_R8, R_RAX, (int32_t)offsetof(struct param, gsu.f));
	    x_mov_ri(&xb, R_R9, (int64_t)(uintptr_t)&stdfloat_gsu);
	    x_alu_rr(&xb, 0x39, R_R8, R_R9);
	    {
		size_t j_slow5 = x_jcc_rel32(&xb, CC_NE);
		x_mov_rm(&xb, R_R8, R_RAX, (int32_t)offsetof(struct param, u.dval));
		x_mov_mr(&xb, R_RBP, dst_off, R_R8);
		x_mov32_mi(&xb, R_RBP, dst_off + FJ_MNUM_OFF_TYPE, MN_FLOAT);
		j_done2 = x_jmp_rel32(&xb);

		x_patch_rel32(&xb, j_slow1);
		x_patch_rel32(&xb, j_slow2);
		x_patch_rel32(&xb, j_slow3);
		x_patch_rel32(&xb, j_slow4);
		x_patch_rel32(&xb, j_slow5);
		x_mov_rr(&xb, R_RDI, R_R12);
		x_mov_ri(&xb, R_RSI, (int64_t)in->a);
		x_lea_rm(&xb, R_RDX, R_RBP, dst_off);
		x_call_abs(&xb, (void *)fj_rt_gpm_read_num);
		fj_x_check_err(&x);
		x_patch_rel32(&xb, j_done1);
		x_patch_rel32(&xb, j_done2);
	    }
	    fj_x_push_type(&x, VT_NUM);
	    break;
	}

	case FOP_STORE_GNUM: {
	    uint8_t vt = fj_x_pop_type(&x);
	    int32_t src_off = FJ_VSTK_OFF(x.sp);
	    fj_x_box_slot(&x, x.sp, vt);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_lea_rm(&xb, R_RDX, R_RBP, src_off);
	    x_call_abs(&xb, (void *)fj_rt_gpm_write_num);
	    fj_x_check_err(&x);
	    if (in->flags)
		fj_x_push_type(&x, VT_NUM);
	    break;
	}

	case FOP_LOAD_GAV: {
	    /* Inline shadow numeric array load (same battle-tested fast path as Tier 2!) */
	    uint8_t it = fj_x_pop_type(&x);
	    int32_t idx_off = FJ_VSTK_OFF(x.sp);
	    int32_t gav_off = (int32_t)(in->a * (int)sizeof(struct psh_num_arr_view));
	    size_t j_s1, j_s2, j_s3, j_s4, j_done;

	    fj_x_load_as_int(&x, x.sp, it, R_RSI); /* rsi = idx1 */
	    x_mov_rm(&xb, R_R8, R_R12, (int32_t)offsetof(struct fj_frame, gavs));
	    if (gav_off) x_alu_ri(&xb, 0, R_R8, gav_off); /* r8 = &gavs[gav_idx] */
	    x_mov_rm(&xb, R_R9, R_R8, (int32_t)offsetof(struct psh_num_arr_view, vals));
	    x_test_rr(&xb, R_R9, R_R9);
	    j_s1 = x_jcc_rel32(&xb, CC_E);
	    x_lea_rm(&xb, R_RCX, R_RSI, -1); /* rcx = pos = idx1 - 1 */
	    x_mov_rm(&xb, R_R10, R_R8, (int32_t)offsetof(struct psh_num_arr_view, len));
	    x_alu_rr(&xb, 0x39, R_R10, R_RCX); /* cmp len, pos -> unsigned pos >= len iff len <= pos */
	    j_s2 = x_jcc_rel32(&xb, CC_BE);
	    x_mov_rm(&xb, R_R10, R_R8, (int32_t)offsetof(struct psh_num_arr_view, tags));
	    x_movzx_rm8_sib(&xb, R_RAX, R_R10, R_RCX);
	    x_alu_ri(&xb, 7, R_RAX, 1);
	    {
		size_t j_hit1 = x_jcc_rel8(&xb, CC_E);
		x_alu_ri(&xb, 7, R_RAX, 2);
		j_s3 = x_jcc_rel32(&xb, CC_NE);
		x_patch_rel8(&xb, j_hit1);
	    }
	    /* Hit! vals[pos] at r9 + pos*16 */
	    x_shift_imm(&xb, 4, R_RCX, 4); /* pos * 16 */
	    x_alu_rr(&xb, 0x01, R_R9, R_RCX);
	    x_mov_rm(&xb, R_RAX, R_R9, FJ_MNUM_OFF_U);
	    x_mov32_rm(&xb, R_RDX, R_R9, FJ_MNUM_OFF_TYPE);
	    x_mov_mr(&xb, R_RBP, idx_off, R_RAX);
	    x_mov32_mr(&xb, R_RBP, idx_off + FJ_MNUM_OFF_TYPE, R_RDX);
	    j_done = x_jmp_rel32(&xb);

	    /* Slow path */
	    x_patch_rel32(&xb, j_s1);
	    x_patch_rel32(&xb, j_s2);
	    x_patch_rel32(&xb, j_s3);
	    (void)j_s4;
	    x_mov_rr(&xb, R_RDX, R_RSI); /* idx1 */
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_lea_rm(&xb, R_RCX, R_RBP, idx_off);
	    x_call_abs(&xb, (void *)fj_rt_gav_read);
	    fj_x_check_err(&x);

	    x_patch_rel32(&xb, j_done);
	    fj_x_push_type(&x, VT_NUM);
	    break;
	}

	case FOP_STORE_GAV: {
	    /* Stack: [..., idx, val] */
	    uint8_t vt = fj_x_pop_type(&x);
	    int32_t val_off = FJ_VSTK_OFF(x.sp);
	    uint8_t it = fj_x_pop_type(&x);
	    int32_t idx_off = FJ_VSTK_OFF(x.sp);
	    int32_t gav_off = (int32_t)(in->a * (int)sizeof(struct psh_num_arr_view));
	    size_t j_s1, j_s2, j_done;

	    fj_x_box_slot(&x, x.sp + 1, vt);
	    fj_x_load_as_int(&x, x.sp, it, R_RSI); /* rsi = idx1 */
	    x_mov_rm(&xb, R_R8, R_R12, (int32_t)offsetof(struct fj_frame, gavs));
	    if (gav_off) x_alu_ri(&xb, 0, R_R8, gav_off);
	    x_mov_rm(&xb, R_R9, R_R8, (int32_t)offsetof(struct psh_num_arr_view, vals));
	    x_test_rr(&xb, R_R9, R_R9);
	    j_s1 = x_jcc_rel32(&xb, CC_E);
	    x_lea_rm(&xb, R_RCX, R_RSI, -1); /* rcx = pos */
	    x_mov_rm(&xb, R_R10, R_R8, (int32_t)offsetof(struct psh_num_arr_view, len));
	    x_alu_rr(&xb, 0x39, R_R10, R_RCX);
	    j_s2 = x_jcc_rel32(&xb, CC_BE);

	    /* Fast inline write into shadow array! */
	    x_mov_rr(&xb, R_R11, R_RCX);
	    x_shift_imm(&xb, 4, R_R11, 4);
	    x_alu_rr(&xb, 0x01, R_R9, R_R11);
	    x_mov_rm(&xb, R_RAX, R_RBP, val_off);
	    x_mov32_rm(&xb, R_RDX, R_RBP, val_off + FJ_MNUM_OFF_TYPE);
	    x_mov_mr(&xb, R_R9, FJ_MNUM_OFF_U, R_RAX);
	    x_mov32_mr(&xb, R_R9, FJ_MNUM_OFF_TYPE, R_RDX);
	    /* tags[pos] = 2 */
	    x_mov_rm(&xb, R_R10, R_R8, (int32_t)offsetof(struct psh_num_arr_view, tags));
	    x_mov8_mi_sib(&xb, R_R10, R_RCX, 2);
	    /* dirty_lo / dirty_hi */
	    x_mov_rm(&xb, R_R10, R_R8, (int32_t)offsetof(struct psh_num_arr_view, dirty_lo));
	    x_mov_rm(&xb, R_R11, R_R10, 0);
	    x_alu_rr(&xb, 0x39, R_R11, R_RCX);
	    {
		size_t j_lo = x_jcc_rel8(&xb, CC_BE);
		x_mov_mr(&xb, R_R10, 0, R_RCX);
		x_patch_rel8(&xb, j_lo);
	    }
	    x_mov_rm(&xb, R_R10, R_R8, (int32_t)offsetof(struct psh_num_arr_view, dirty_hi));
	    x_mov_rm(&xb, R_R11, R_R10, 0);
	    x_lea_rm(&xb, R_RDX, R_RCX, 1); /* exclusive upper bound = pos + 1 */
	    x_alu_rr(&xb, 0x39, R_R11, R_RDX);
	    {
		size_t j_hi = x_jcc_rel8(&xb, CC_AE);
		x_mov_mr(&xb, R_R10, 0, R_RDX);
		x_patch_rel8(&xb, j_hi);
	    }
	    j_done = x_jmp_rel32(&xb);

	    /* Slow path */
	    x_patch_rel32(&xb, j_s1);
	    x_patch_rel32(&xb, j_s2);
	    x_mov_rr(&xb, R_RDX, R_RSI);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_lea_rm(&xb, R_RCX, R_RBP, val_off);
	    x_call_abs(&xb, (void *)fj_rt_gav_write);
	    fj_x_check_err(&x);

	    x_patch_rel32(&xb, j_done);
	    if (in->flags) {
		x_mov_rm(&xb, R_RAX, R_RBP, val_off);
		x_mov32_rm(&xb, R_RDX, R_RBP, val_off + FJ_MNUM_OFF_TYPE);
		x_mov_mr(&xb, R_RBP, idx_off, R_RAX);
		x_mov32_mr(&xb, R_RBP, idx_off + FJ_MNUM_OFF_TYPE, R_RDX);
		fj_x_push_type(&x, VT_NUM);
	    }
	    break;
	}

	case FOP_LOAD_LSTR_NUM: {
	    int32_t dst_off = FJ_VSTK_OFF(x.sp);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_lea_rm(&xb, R_RDX, R_RBP, dst_off);
	    x_call_abs(&xb, (void *)fj_rt_lstr_num);
	    fj_x_check_err(&x);
	    fj_x_push_type(&x, VT_NUM);
	    break;
	}

	case FOP_LOAD_LARR_NUM: {
	    uint8_t it = fj_x_pop_type(&x);
	    int32_t dst_off = FJ_VSTK_OFF(x.sp);
	    fj_x_load_as_int(&x, x.sp, it, R_RDX);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_lea_rm(&xb, R_RCX, R_RBP, dst_off);
	    x_call_abs(&xb, (void *)fj_rt_larr_num);
	    fj_x_check_err(&x);
	    fj_x_push_type(&x, VT_NUM);
	    break;
	}

	case FOP_LOAD_ARG_NUM: {
	    int32_t dst_off = FJ_VSTK_OFF(x.sp);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_lea_rm(&xb, R_RDX, R_RBP, dst_off);
	    x_call_abs(&xb, (void *)fj_rt_arg_num);
	    fj_x_check_err(&x);
	    fj_x_push_type(&x, VT_NUM);
	    break;
	}

	case FOP_LOAD_ARGC:
	    x_mov32_rm(&xb, R_RAX, R_R12, (int32_t)offsetof(struct fj_frame, argc));
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_LOAD_SLEN:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_slen);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_LOAD_MLEN:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_mlen);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_LOAD_LARR_LEN:
	    x_mov_rm(&xb, R_RAX, R_R12, (int32_t)offsetof(struct fj_frame, arrs));
	    x_mov_rm(&xb, R_RAX, R_RAX,
		     (int32_t)(in->a * (int)sizeof(struct fj_arr) +
			       (int)offsetof(struct fj_arr, len)));
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_LOAD_GARR_LEN:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_garr_len);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	case FOP_STORE_TINT: {
	    uint8_t vt = fj_x_pop_type(&x);
	    fj_x_load_as_int(&x, x.sp, vt, R_RAX);
	    x_mov_rm(&xb, R_RCX, R_R12, (int32_t)offsetof(struct fj_frame, tints));
	    x_mov_mr(&xb, R_RCX, (int32_t)(in->a * 8), R_RAX);
	    break;
	}

	case FOP_STORE_TFLT: {
	    uint8_t vt = fj_x_pop_type(&x);
	    fj_x_load_as_flt(&x, x.sp, vt, 0);
	    x_mov_rm(&xb, R_RCX, R_R12, (int32_t)offsetof(struct fj_frame, tflts));
	    x_movsd_mx(&xb, R_RCX, (int32_t)(in->a * 8), 0);
	    break;
	}

	case FOP_STORE_TNUM: {
	    uint8_t vt = fj_x_pop_type(&x);
	    int32_t soff = FJ_VSTK_OFF(x.sp);
	    fj_x_box_slot(&x, x.sp, vt);
	    x_mov_rm(&xb, R_RCX, R_R12, (int32_t)offsetof(struct fj_frame, tnums));
	    x_mov_rm(&xb, R_RAX, R_RBP, soff);
	    x_mov32_rm(&xb, R_RDX, R_RBP, soff + FJ_MNUM_OFF_TYPE);
	    x_mov_mr(&xb, R_RCX, (int32_t)(in->a * 16), R_RAX);
	    x_mov32_mr(&xb, R_RCX, (int32_t)(in->a * 16 + FJ_MNUM_OFF_TYPE), R_RDX);
	    break;
	}

	/* === Unary Ops === */
	case FOP_NEG: {
	    uint8_t vt = (x.sp > 0) ? x.stype[x.sp - 1] : VT_INT;
	    int32_t off = FJ_VSTK_OFF(x.sp - 1);
	    if (vt == VT_INT) {
		x_mov_rm(&xb, R_RAX, R_RBP, off);
		x_neg_r(&xb, R_RAX);
		x_mov_mr(&xb, R_RBP, off, R_RAX);
	    } else if (vt == VT_FLT) {
		x_mov_ri(&xb, R_RAX, (int64_t)0x8000000000000000ULL);
		x_mov_rm(&xb, R_RCX, R_RBP, off);
		x_alu_rr(&xb, 0x31, R_RCX, R_RAX);
		x_mov_mr(&xb, R_RBP, off, R_RCX);
	    } else {
		size_t j_flt, j_done;
		x_mov32_rm(&xb, R_R11, R_RBP, off + FJ_MNUM_OFF_TYPE);
		x_test_ri(&xb, R_R11, MN_FLOAT);
		j_flt = x_jcc_rel8(&xb, CC_NE);
		x_mov_rm(&xb, R_RAX, R_RBP, off);
		x_neg_r(&xb, R_RAX);
		x_mov_mr(&xb, R_RBP, off, R_RAX);
		j_done = x_jmp_rel8(&xb);
		x_patch_rel8(&xb, j_flt);
		x_mov_ri(&xb, R_RAX, (int64_t)0x8000000000000000ULL);
		x_mov_rm(&xb, R_RCX, R_RBP, off);
		x_alu_rr(&xb, 0x31, R_RCX, R_RAX);
		x_mov_mr(&xb, R_RBP, off, R_RCX);
		x_patch_rel8(&xb, j_done);
	    }
	    break;
	}

	case FOP_BNOT: {
	    uint8_t vt = fj_x_pop_type(&x);
	    fj_x_load_as_int(&x, x.sp, vt, R_RAX);
	    x_not_r(&xb, R_RAX);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;
	}

	case FOP_LNOT:
	case FOP_TOBOOL:
	    fj_x_pop_test_nz(&x);
	    x_setcc_zx(&xb, (in->op == FOP_LNOT) ? CC_E : CC_NE, R_RAX);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(x.sp), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;

	/* === Bitwise / Shift (Always Int) === */
	case FOP_BAND:
	case FOP_BOR:
	case FOP_BXOR:
	case FOP_SHL:
	case FOP_SHR: {
	    uint8_t rt = fj_x_pop_type(&x);
	    int rslot = x.sp;
	    uint8_t lt = fj_x_pop_type(&x);
	    int lslot = x.sp;
	    fj_x_load_as_int(&x, lslot, lt, R_RAX);
	    fj_x_load_as_int(&x, rslot, rt, R_RCX);
	    fj_x_emit_int_binop(&x, in->op);
	    x_mov_mr(&xb, R_RBP, FJ_VSTK_OFF(lslot), R_RAX);
	    fj_x_push_type(&x, VT_INT);
	    break;
	}

	/* === Polymorphic Arithmetic & Comparisons === */
	case FOP_ADD:
	case FOP_SUB:
	case FOP_MUL:
	case FOP_DIV:
	case FOP_MOD:
	case FOP_POW:
	case FOP_CMP_LT:
	case FOP_CMP_LE:
	case FOP_CMP_GT:
	case FOP_CMP_GE:
	case FOP_CMP_EQ:
	case FOP_CMP_NE: {
	    int is_cmp = (in->op >= FOP_CMP_LT && in->op <= FOP_CMP_NE);
	    uint8_t rt = fj_x_pop_type(&x);
	    int rslot = x.sp;
	    uint8_t lt = fj_x_pop_type(&x);
	    int lslot = x.sp;
	    int32_t loff = FJ_VSTK_OFF(lslot);
	    int32_t roff = FJ_VSTK_OFF(rslot);

	    if (lt == VT_INT && rt == VT_INT) {
		x_mov_rm(&xb, R_RAX, R_RBP, loff);
		x_mov_rm(&xb, R_RCX, R_RBP, roff);
		fj_x_emit_int_binop(&x, in->op);
		x_mov_mr(&xb, R_RBP, loff, R_RAX);
		fj_x_push_type(&x, VT_INT);
	    } else if (lt == VT_FLT || rt == VT_FLT) {
		fj_x_load_as_flt(&x, lslot, lt, 0);
		fj_x_load_as_flt(&x, rslot, rt, 1);
		fj_x_emit_flt_binop(&x, in->op);
		if (is_cmp) {
		    x_mov_mr(&xb, R_RBP, loff, R_RAX);
		    fj_x_push_type(&x, VT_INT);
		} else {
		    x_movsd_mx(&xb, R_RBP, loff, 0);
		    fj_x_push_type(&x, VT_FLT);
		}
	    } else {
		/* At least one VT_NUM: inline runtime type dispatch! */
		size_t j_flt, j_done;
		fj_x_box_slot(&x, lslot, lt);
		fj_x_box_slot(&x, rslot, rt);
		x_mov32_rm(&xb, R_R11, R_RBP, loff + FJ_MNUM_OFF_TYPE);
		x_mov32_rm(&xb, R_R10, R_RBP, roff + FJ_MNUM_OFF_TYPE);
		x_alu_rr(&xb, 0x09, R_R11, R_R10);
		x_test_ri(&xb, R_R11, MN_FLOAT);
		j_flt = x_jcc_rel32(&xb, CC_NE);

		/* Both int fast path */
		x_mov_rm(&xb, R_RAX, R_RBP, loff);
		x_mov_rm(&xb, R_RCX, R_RBP, roff);
		fj_x_emit_int_binop(&x, in->op);
		x_mov_mr(&xb, R_RBP, loff, R_RAX);
		if (!is_cmp)
		    x_mov32_mi(&xb, R_RBP, loff + FJ_MNUM_OFF_TYPE, MN_INTEGER);
		j_done = x_jmp_rel32(&xb);

		/* Float path */
		x_patch_rel32(&xb, j_flt);
		fj_x_load_as_flt(&x, lslot, VT_NUM, 0);
		fj_x_load_as_flt(&x, rslot, VT_NUM, 1);
		fj_x_emit_flt_binop(&x, in->op);
		if (is_cmp) {
		    x_mov_mr(&xb, R_RBP, loff, R_RAX);
		} else {
		    x_movsd_mx(&xb, R_RBP, loff, 0);
		    x_mov32_mi(&xb, R_RBP, loff + FJ_MNUM_OFF_TYPE, MN_FLOAT);
		}
		x_patch_rel32(&xb, j_done);
		fj_x_push_type(&x, is_cmp ? VT_INT : VT_NUM);
	    }
	    break;
	}

	case FOP_MFUNC: {
	    int mf_idx = in->a;
	    int argc = in->b;
	    const char *mname = fn->mfunc_names[mf_idx];
	    /* Inline SSE2 fast paths for sqrt(x) and abs(x)/fabs(x)! */
	    if (argc == 1 && strcmp(mname, "sqrt") == 0) {
		uint8_t at = fj_x_pop_type(&x);
		int aslot = x.sp;
		fj_x_load_as_flt(&x, aslot, at, 0);
		/* Check x >= 0.0; if negative, let zsh mathfunc report error cleanly */
		x_xorpd_xx(&xb, 1, 1);
		x_ucomisd_xx(&xb, 0, 1);
		{
		    size_t j_neg = x_jcc_rel8(&xb, CC_B);
		    x_sse_op_xx(&xb, 0x51, 0, 0); /* sqrtsd xmm0, xmm0 */
		    x_movsd_mx(&xb, R_RBP, FJ_VSTK_OFF(aslot), 0);
		    {
			size_t j_done = x_jmp_rel32(&xb);
			x_patch_rel8(&xb, j_neg);
			x_movsd_mx(&xb, R_RBP, FJ_MNUM_TMP0, 0);
			x_mov32_mi(&xb, R_RBP, FJ_MNUM_TMP0 + FJ_MNUM_OFF_TYPE, MN_FLOAT);
			x_mov_rr(&xb, R_RDI, R_R12);
			x_mov_ri(&xb, R_RSI, (int64_t)mf_idx);
			x_mov_ri(&xb, R_RDX, 1);
			x_lea_rm(&xb, R_RCX, R_RBP, FJ_MNUM_TMP0);
			x_lea_rm(&xb, R_R8, R_RBP, FJ_VSTK_OFF(aslot));
			x_call_abs(&xb, (void *)fj_rt_call_mfunc);
			fj_x_check_err(&x);
			x_patch_rel32(&xb, j_done);
		    }
		}
		fj_x_push_type(&x, VT_FLT);
		break;
	    }
	    if (argc == 1 && (strcmp(mname, "fabs") == 0 || strcmp(mname, "abs") == 0)) {
		uint8_t at = fj_x_pop_type(&x);
		int aslot = x.sp;
		int32_t aoff = FJ_VSTK_OFF(aslot);
		if (at == VT_FLT || strcmp(mname, "fabs") == 0) {
		    fj_x_load_as_flt(&x, aslot, at, 0);
		    x_mov_ri(&xb, R_RAX, (int64_t)0x7fffffffffffffffULL);
		    x_movq_xr(&xb, 1, R_RAX);
		    x_andpd_xx(&xb, 0, 1);
		    x_movsd_mx(&xb, R_RBP, aoff, 0);
		    fj_x_push_type(&x, VT_FLT);
		    break;
		}
		if (at == VT_INT) {
		    x_mov_rm(&xb, R_RAX, R_RBP, aoff);
		    x_test_rr(&xb, R_RAX, R_RAX);
		    {
			size_t j_pos = x_jcc_rel8(&xb, CC_GE);
			x_neg_r(&xb, R_RAX);
			x_patch_rel8(&xb, j_pos);
		    }
		    x_mov_mr(&xb, R_RBP, aoff, R_RAX);
		    fj_x_push_type(&x, VT_INT);
		    break;
		}
		/* Inline VT_NUM abs(): preserves int/float type cleanly! */
		{
		    size_t j_flt, j_pos, j_done;
		    x_mov32_rm(&xb, R_R11, R_RBP, aoff + FJ_MNUM_OFF_TYPE);
		    x_test_ri(&xb, R_R11, MN_FLOAT);
		    j_flt = x_jcc_rel8(&xb, CC_NE);
		    x_mov_rm(&xb, R_RAX, R_RBP, aoff);
		    x_test_rr(&xb, R_RAX, R_RAX);
		    j_pos = x_jcc_rel8(&xb, CC_GE);
		    x_neg_r(&xb, R_RAX);
		    x_patch_rel8(&xb, j_pos);
		    x_mov_mr(&xb, R_RBP, aoff, R_RAX);
		    j_done = x_jmp_rel8(&xb);
		    x_patch_rel8(&xb, j_flt);
		    x_mov_ri(&xb, R_RAX, (int64_t)0x7fffffffffffffffULL);
		    x_mov_rm(&xb, R_RCX, R_RBP, aoff);
		    x_alu_rr(&xb, 0x21, R_RCX, R_RAX);
		    x_mov_mr(&xb, R_RBP, aoff, R_RCX);
		    x_patch_rel8(&xb, j_done);
		    fj_x_push_type(&x, VT_NUM);
		    break;
		}
	    }
	    /* Generic C mathfunc call (sin, cos, atan, floor, ceil, int, etc.) */
	    {
		int base_sp = x.sp - argc;
		int k;
		if (base_sp < 0) { xb.err = 1; break; }
		for (k = 0; k < argc; k++) {
		    int s = base_sp + k;
		    int32_t soff = FJ_VSTK_OFF(s);
		    int32_t toff = FJ_MNUM_TMP0 - 16 * (argc - 1 - k);
		    fj_x_box_slot(&x, s, x.stype[s]);
		    x_mov_rm(&xb, R_RAX, R_RBP, soff);
		    x_mov32_rm(&xb, R_RDX, R_RBP, soff + FJ_MNUM_OFF_TYPE);
		    x_mov_mr(&xb, R_RBP, toff, R_RAX);
		    x_mov32_mr(&xb, R_RBP, toff + FJ_MNUM_OFF_TYPE, R_RDX);
		}
		x.sp = base_sp;
		x_mov_rr(&xb, R_RDI, R_R12);
		x_mov_ri(&xb, R_RSI, (int64_t)mf_idx);
		x_mov_ri(&xb, R_RDX, (int64_t)argc);
		x_lea_rm(&xb, R_RCX, R_RBP, FJ_MNUM_TMP0 - 16 * (argc - 1));
		x_lea_rm(&xb, R_R8, R_RBP, FJ_VSTK_OFF(base_sp));
		x_call_abs(&xb, (void *)fj_rt_call_mfunc);
		fj_x_check_err(&x);
		fj_x_push_type(&x, VT_NUM);
	    }
	    break;
	}

	/* === Strings, Arrays, Assoc, Conds, Case, Printf, Loops, Calls, Cold === */
	case FOP_ASSIGN_LSTR:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_assign_lstr);
	    break;

	case FOP_ASSIGN_GSTR:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_assign_gstr);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSIGN_LINT_SVAL:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_assign_lint_sval);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSIGN_LFLT_SVAL:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_assign_lflt_sval);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSIGN_LARR_CLEAR:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_larr_clear);
	    break;

	case FOP_ASSIGN_LARR_PUSH:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_larr_push);
	    break;

	case FOP_ASSIGN_LARR_ELEM:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, in->imm);
	    x_mov_ri(&xb, R_R8, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_larr_elem);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSIGN_LARR_CHARSPLIT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_larr_charsplit);
	    break;

	case FOP_ASSIGN_LARR_LINESPLIT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_larr_linesplit);
	    break;

	case FOP_ASSIGN_LARR_PPARAMS:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_larr_pparams);
	    break;

	case FOP_ASSIGN_GARR_CLEAR:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_garr_clear);
	    break;

	case FOP_ASSIGN_GARR_PUSH:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_garr_push);
	    break;

	case FOP_ASSIGN_GARR_ELEM:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, in->imm);
	    x_mov_ri(&xb, R_R8, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_garr_elem);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSIGN_GARR_CHARSPLIT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_garr_charsplit);
	    break;

	case FOP_ASSOC_CLEAR:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_assoc_clear);
	    break;

	case FOP_ASSOC_SET_I2:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (in->imm >> 16) & 0xffff);
	    x_mov_ri(&xb, R_R8, in->imm & 0xffff);
	    x_call_abs(&xb, (void *)fj_rt_assoc_set_i2);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSOC_SET_S:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, in->imm);
	    x_call_abs(&xb, (void *)fj_rt_assoc_set_s);
	    fj_x_check_err(&x);
	    break;

	case FOP_ASSOC_HAS_I2:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (in->imm >> 16) & 0xffff);
	    x_mov_ri(&xb, R_RCX, in->imm & 0xffff);
	    x_call_abs(&xb, (void *)fj_rt_assoc_has_i2);
	    break;

	case FOP_COND_NONEMPTY:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_cond_nonempty);
	    break;

	case FOP_COND_STREQ:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_cond_streq);
	    break;

	case FOP_COND_BMAP:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_cond_bmap);
	    break;

	case FOP_COND_PREFIX_DYN:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_cond_prefix_dyn);
	    break;

	case FOP_COND_PAT_VAR:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_cond_pat_var);
	    break;

	case FOP_COND_OPT_MB:
	    /* lastval = (nomultibyte != 0) ^ (negate != 0) */
	    x_mov32_rm(&xb, R_RAX, R_R12, (int32_t)offsetof(struct fj_frame, nomultibyte));
	    x_test_rr(&xb, R_RAX, R_RAX);
	    x_setcc_zx(&xb, in->a ? CC_E : CC_NE, R_RAX);
	    x_mov32_mr(&xb, R_R12, (int32_t)offsetof(struct fj_frame, lastval), R_RAX);
	    break;

	case FOP_CASE_EVAL:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_case_eval);
	    break;

	case FOP_CASE_MATCH_LIT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_case_match_lit);
	    x_test_rr(&xb, R_RAX, R_RAX);
	    x_jcc_lbl(&xb, CC_NE, in->b);
	    break;

	case FOP_CASE_MATCH_BMAP:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_case_match_bmap);
	    x_test_rr(&xb, R_RAX, R_RAX);
	    x_jcc_lbl(&xb, CC_NE, in->b);
	    break;

	case FOP_PRINTF_ORD:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_printf_ord);
	    break;

	case FOP_PRINTF_PCTHEX:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->b);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->flags);
	    x_call_abs(&xb, (void *)fj_rt_printf_pcthex);
	    break;

	case FOP_FOR_ITER_INIT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)in->flags);
	    x_mov_ri(&xb, R_RCX, (int64_t)in->b);
	    x_call_abs(&xb, (void *)fj_rt_for_init);
	    break;

	case FOP_FOR_ITER_NEXT: {
	    int spec1 = (int)(uint32_t)(in->imm & 0xffffffffLL);
	    int spec2 = (int)(int32_t)(in->imm >> 32);
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_mov_ri(&xb, R_RDX, (int64_t)spec1);
	    x_mov_ri(&xb, R_RCX, (int64_t)spec2);
	    x_call_abs(&xb, (void *)fj_rt_for_next);
	    x_test_rr(&xb, R_RAX, R_RAX);
	    x_jcc_lbl(&xb, CC_E, in->b);
	    break;
	}

	case FOP_CALL_DIRECT:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_call_direct);
	    fj_x_check_err(&x);
	    break;

	case FOP_EXEC_COLD:
	    x_mov_rr(&xb, R_RDI, R_R12);
	    x_mov_ri(&xb, R_RSI, (int64_t)in->a);
	    x_call_abs(&xb, (void *)fj_rt_exec_cold);
	    fj_x_check_err(&x);
	    x_cmp32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, ret_flag), 0);
	    x_jcc_lbl(&xb, CC_NE, epilogue_lbl);
	    if (in->b >= 0) {
		/* Handle break / continue triggered inside cold block in loop */
		size_t j_nobrk;
		x_mov32_rm(&xb, R_RAX, R_R12, (int32_t)offsetof(struct fj_frame, break_cnt));
		x_test_rr(&xb, R_RAX, R_RAX);
		j_nobrk = x_jcc_rel32(&xb, CC_E);
		x_alu_ri(&xb, 5, R_RAX, 1); /* break_cnt-- */
		x_mov32_mr(&xb, R_R12, (int32_t)offsetof(struct fj_frame, break_cnt), R_RAX);
		if (in->imm >= 0) {
		    size_t j_brk = x_jcc_rel8(&xb, CC_NE);
		    x_cmp32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, cont_flag), 0);
		    {
			size_t j_brk2 = x_jcc_rel8(&xb, CC_E);
			x_mov32_mi(&xb, R_R12, (int32_t)offsetof(struct fj_frame, cont_flag), 0);
			x_jmp_lbl(&xb, (int)in->imm);
			x_patch_rel8(&xb, j_brk2);
		    }
		    x_patch_rel8(&xb, j_brk);
		}
		x_jmp_lbl(&xb, in->b);
		x_patch_rel32(&xb, j_nobrk);
	    }
	    break;
	}
    }

    /* === Epilogue === */
    lbl_off[epilogue_lbl] = (int32_t)xb.len;
    x_alu_ri(&xb, 0, R_RSP, FJ_FRAME_SIZE);
    x_pop(&xb, R_R15);
    x_pop(&xb, R_R14);
    x_pop(&xb, R_R13);
    x_pop(&xb, R_R12);
    x_pop(&xb, R_RBX);
    x_pop(&xb, R_RBP);
    x_ret(&xb);

    {
	int res_ok = !xb.err && x_resolve_fixups(&xb, lbl_off, (unsigned)(epilogue_lbl + 1));
	if (res_ok) {
	    published = (fj_entry_fn)psh_jit_publish_code(codebuf, xb.len);
	} else if (fj_debug()) {
	    fprintf(stderr, "  [fjit-x64-diag] %s err=%d len=%zu nfix=%u sp=%d\n",
		    fn->fname, xb.err, xb.len, xb.nfixups, x.sp);
	}
    }
    free(codebuf);
    return published;
}

/* =========================================================================
 * Top-Level Compiler Driver & Frame Executor
 * ========================================================================= */

static void
fj_comp_cleanup_on_fail(struct fj_comp *c)
{
    int i;
    free(c->ins);
    for (i = 0; i < c->nlocals; i++) free(c->locals[i].name);
    for (i = 0; i < c->ngpms; i++) free(c->gpm_meta[i].name);
    for (i = 0; i < c->nref_globals; i++) free(c->ref_globals[i]);
    for (i = 0; i < c->nlits; i++) free(c->lit_strs[i]);
    for (i = 0; i < c->ncallsites; i++) free(c->callsites[i].name);
    for (i = 0; i < c->nmfuncs; i++) free(c->mfunc_names[i]);
    for (i = 0; i < c->ncold_decl_names; i++) free(c->cold_decl_names[i]);
}

static void
fj_compile_shfunc(Shfunc shf, struct fj_func *fn)
{
    struct fj_comp comp;
    Wordcode pc;
    int i, has_hot_ir = 0;

    if (!psh_jit_is_enabled_ext()) {
	fn->status = FJ_ST_REJECTED;
	return;
    }

    memset(&comp, 0, sizeof(comp));
    for (i = 0; i < FJ_MAX_STRS; i++) comp.str_const_lit[i] = -1;
    comp.fn = fn;
    comp.eprog = shf->funcdef;
    if (shf->funcdef->strs &&
	(const char *)shf->funcdef->strs > (const char *)shf->funcdef->prog)
	comp.prog_end = (Wordcode)shf->funcdef->strs;
    else
	comp.prog_end = shf->funcdef->prog + (shf->funcdef->len / (int)sizeof(wordcode));
    comp.ins = (struct fj_ins *)malloc(FJ_MAX_INS * sizeof(struct fj_ins));
    comp.cur_nomb = !isset(MULTIBYTE);
    comp.cur_extglob = isset(EXTENDEDGLOB);
    if (!comp.ins) {
	fn->status = FJ_ST_REJECTED;
	return;
    }

    fn->status = FJ_ST_COMPILING;
    fn->eprog = shf->funcdef;
    fn->shf = shf;
    fn->fname = strdup(shf->node.nam ? shf->node.nam : "");

    pc = shf->funcdef->prog;
    fj_compile_list(&comp, &pc, comp.prog_end, 1);

    /* Ensure at least some hot IR exists (don't wrap a 100%-cold function) */
    if (!comp.failed) {
	for (i = 0; i < comp.nins; i++) {
	    uint8_t op = comp.ins[i].op;
	    if (op != FOP_NOP && op != FOP_LABEL && op != FOP_EXEC_COLD &&
		op != FOP_SET_STATUS && op != FOP_SET_NOMB) {
		has_hot_ir = 1;
		break;
	    }
	}
	if (!has_hot_ir)
	    fj_fail(&comp, "no hot IR");
    }

    /* Verify no non-tail cold-declared local was referenced by later JIT code
     * or by any subsequent cold block */
    if (!comp.failed && comp.ncold_decl_names > 0) {
	int j;
	if (fn->reads_unknown_globals)
	    fj_fail(&comp, "cold setup local with unknown-global cold block");
	for (i = 0; i < comp.ncold_decl_names && !comp.failed; i++) {
	    for (j = 0; j < comp.ngpms; j++) {
		if (strcmp(comp.cold_decl_names[i], comp.gpm_meta[j].name) == 0) {
		    fj_fail(&comp, "cold setup local escaped into JIT");
		    break;
		}
	    }
	    for (j = 0; j < comp.nref_globals && !comp.failed; j++) {
		if (comp.ref_last_cold_site[j] > comp.cold_decl_site[i] &&
		    strcmp(comp.cold_decl_names[i], comp.ref_globals[j]) == 0) {
		    fj_fail(&comp, "cold setup local used in later cold site");
		    break;
		}
	    }
	}
    }

    /* Verify all direct callsite targets currently exist; dynamic-scoping
     * esc_mask is resolved lazily per executed callsite in fj_rt_call_direct
     * (avoiding compiling or scanning never-executed cold branches). */
    if (!comp.failed && comp.ncallsites > 0) {
	for (i = 0; i < comp.ncallsites; i++) {
	    HashNode hn = shfunctab->getnode(shfunctab, comp.callsites[i].name);
	    if (!hn || (hn->flags & DISABLED)) {
		fj_fail(&comp, "callsite target missing");
		break;
	    }
	}
    }

    for (i = 0; i < comp.ncold_decl_names; i++)
	free(comp.cold_decl_names[i]);
    comp.ncold_decl_names = 0;

    /* Reject functions whose only hot IR is local-variable init straight into a
     * function-end cold tail: running directly in doshfunc avoids double work. */
    if (!comp.failed && comp.ncoldsites == 1 && comp.coldsites[0].is_func_tail &&
	comp.nins > 0 && comp.ins[comp.nins - 1].op == FOP_EXEC_COLD) {
	int only_preamble = 1;
	for (i = 0; i < comp.nins - 1; i++) {
	    uint8_t op = comp.ins[i].op;
	    if (op != FOP_LOCAL_LIVE && op != FOP_ASSIGN_LSTR &&
		op != FOP_ASSIGN_LINT_SVAL && op != FOP_ASSIGN_LFLT_SVAL &&
		op != FOP_ASSIGN_LARR_CLEAR && op != FOP_ASSIGN_LARR_PPARAMS &&
		op != FOP_SET_STATUS) {
		only_preamble = 0;
		break;
	    }
	}
	if (only_preamble)
	    fj_fail(&comp, "only local-init before cold tail");
    }

    if (comp.failed) {
	if (fj_debug())
	    fprintf(stderr, "[fjit] REJECT %s: %s\n",
		    fn->fname, comp.reject_reason ? comp.reject_reason : "?");
	fj_comp_cleanup_on_fail(&comp);
	free(fn->fname);
	fn->fname = NULL;
	fn->status = FJ_ST_REJECTED;
	return;
    }

    /* Transfer metadata & pools into fn BEFORE x64 codegen */
    fn->nints = comp.nints;
    fn->nflts = comp.nflts;
    fn->nstrs = comp.nstrs;
    fn->narrs = comp.narrs;
    fn->ngpms = comp.ngpms;
    fn->ngavs = comp.ngavs;
    fn->ntints = comp.ntints;
    fn->ntflts = comp.ntflts;
    fn->ntnums = comp.ntnums;
    fn->niters = comp.niters;
    for (i = 0; i < comp.ngavs; i++) fn->gav_gpm_idx[i] = comp.gav_gpm_idx[i];

    fn->nlocals = comp.nlocals;
    if (comp.nlocals) {
	fn->locals = (struct fj_local_meta *)malloc((size_t)comp.nlocals * sizeof(*fn->locals));
	memcpy(fn->locals, comp.locals, (size_t)comp.nlocals * sizeof(*fn->locals));
    }
    if (comp.ngpms) {
	fn->gpm_meta = (struct fj_gpm_meta *)malloc((size_t)comp.ngpms * sizeof(*fn->gpm_meta));
	memcpy(fn->gpm_meta, comp.gpm_meta, (size_t)comp.ngpms * sizeof(*fn->gpm_meta));
    }
    fn->nref_globals = comp.nref_globals;
    if (comp.nref_globals) {
	fn->ref_globals = (char **)malloc((size_t)comp.nref_globals * sizeof(char *));
	memcpy(fn->ref_globals, comp.ref_globals, (size_t)comp.nref_globals * sizeof(char *));
    }
    fn->nlits = comp.nlits;
    if (comp.nlits) {
	fn->lit_strs = (char **)malloc((size_t)comp.nlits * sizeof(char *));
	fn->lit_lens = (size_t *)malloc((size_t)comp.nlits * sizeof(size_t));
	fn->lit_asc = (unsigned char *)malloc((size_t)comp.nlits);
	memcpy(fn->lit_strs, comp.lit_strs, (size_t)comp.nlits * sizeof(char *));
	memcpy(fn->lit_lens, comp.lit_lens, (size_t)comp.nlits * sizeof(size_t));
	memcpy(fn->lit_asc, comp.lit_asc, (size_t)comp.nlits);
    }
    fn->nsvals = comp.nsvals;
    if (comp.nsvals) {
	fn->svals = (struct fj_sval *)malloc((size_t)comp.nsvals * sizeof(*fn->svals));
	memcpy(fn->svals, comp.svals, (size_t)comp.nsvals * sizeof(*fn->svals));
    }
    fn->nbmaps = comp.nbmaps;
    if (comp.nbmaps) {
	fn->bmaps = (struct fj_bmap *)malloc((size_t)comp.nbmaps * sizeof(*fn->bmaps));
	memcpy(fn->bmaps, comp.bmaps, (size_t)comp.nbmaps * sizeof(*fn->bmaps));
    }
    fn->ntmpls = comp.ntmpls;
    if (comp.ntmpls) {
	fn->tmpls = (struct fj_tmpl *)malloc((size_t)comp.ntmpls * sizeof(*fn->tmpls));
	memcpy(fn->tmpls, comp.tmpls, (size_t)comp.ntmpls * sizeof(*fn->tmpls));
    }
    fn->nforlists = comp.nforlists;
    if (comp.nforlists) {
	fn->forlists = (struct fj_forlist *)malloc((size_t)comp.nforlists * sizeof(*fn->forlists));
	memcpy(fn->forlists, comp.forlists, (size_t)comp.nforlists * sizeof(*fn->forlists));
    }
    fn->ncallsites = comp.ncallsites;
    if (comp.ncallsites) {
	fn->callsites = (struct fj_callsite *)malloc((size_t)comp.ncallsites * sizeof(*fn->callsites));
	memcpy(fn->callsites, comp.callsites, (size_t)comp.ncallsites * sizeof(*fn->callsites));
    }
    fn->ncoldsites = comp.ncoldsites;
    if (comp.ncoldsites) {
	fn->coldsites = (struct fj_coldsite *)malloc((size_t)comp.ncoldsites * sizeof(*fn->coldsites));
	memcpy(fn->coldsites, comp.coldsites, (size_t)comp.ncoldsites * sizeof(*fn->coldsites));
    }
    fn->nmfuncs = comp.nmfuncs;
    if (comp.nmfuncs) {
	fn->mfunc_names = (char **)malloc((size_t)comp.nmfuncs * sizeof(char *));
	fn->mfuncs = (MathFunc *)calloc((size_t)comp.nmfuncs, sizeof(MathFunc));
	memcpy(fn->mfunc_names, comp.mfunc_names, (size_t)comp.nmfuncs * sizeof(char *));
	for (i = 0; i < comp.nmfuncs; i++)
	    fn->mfuncs[i] = getmathfunc(fn->mfunc_names[i], 0);
    }

    fn->code = fj_emit_x64(&comp, fn);
    free(comp.ins);

    if (!fn->code) {
	if (fj_debug())
	    fprintf(stderr, "[fjit] X64-FAIL %s\n", fn->fname);
	{
	    Wordcode pk = fn->prog_key;
	    unsigned long eg = fn->eprog_gen;
	    fj_func_free_pools(fn);
	    fn->prog_key = pk;
	    fn->eprog_gen = eg;
	    fn->status = FJ_ST_REJECTED;
	}
	return;
    }

    fn->status = FJ_ST_COMPILED;
    if (fj_debug())
	fprintf(stderr, "[fjit] COMPILED %s (ir=%d, ints=%d flts=%d strs=%d arrs=%d gpms=%d gavs=%d calls=%d cold=%d)\n",
		fn->fname, comp.nins, fn->nints, fn->nflts, fn->nstrs, fn->narrs,
		fn->ngpms, fn->ngavs, fn->ncallsites, fn->ncoldsites);
}

static struct fj_func *
fj_get_or_compile(Shfunc shf)
{
    struct fj_func *fn;
    if (!psh_jit_is_enabled_ext() || !fj_shfunc_eligible(shf))
	return NULL;
    fn = fj_cache_lookup(shf->funcdef->prog, 1);
    if (!fn) return NULL;
    if (fn->status == FJ_ST_COMPILED)
	return fn;
    if (fn->status == FJ_ST_REJECTED)
	return NULL;
    fn->call_count++;
    if (fn->call_count < 2)
	return NULL; /* compile on call #2 */
    fj_compile_shfunc(shf, fn);
    return (fn->status == FJ_ST_COMPILED) ? fn : NULL;
}

static int
fj_exec_compiled(struct fj_func *fn,
		 const char **argv_ptr, size_t *argv_len,
		 unsigned char *argv_asc, int argc,
		 int *ret_out)
{
    struct fj_frame fr;
    int i, k;
    int saved_breaks = breaks;
    int did_queue = 0;

    if (fj_depth >= FJ_MAX_DEPTH)
	return 0;
    /* Functions with cold interpreter tails need starttrapscope/endtrapscope
     * if an outer SIGEXIT trap is active; let doshfunc() handle them natively. */
    if (fn->ncoldsites > 0 && sigtrapped[SIGEXIT])
	return 0;

    /* Minimal fast initialization: only active slot counts! */
    fr.ints = fr.ints_buf;
    fr.flts = fr.flts_buf;
    fr.gpms = fn->gpms;
    fr.strs = fr.strs_buf;
    fr.arrs = fr.arrs_buf;
    fr.gavs = fr.gavs_buf;
    fr.tints = fr.tints_buf;
    fr.tflts = fr.tflts_buf;
    fr.tnums = fr.tnums_buf;
    fr.lastval = 0;
    fr.ret_flag = 0;
    fr.ret_val = 0;
    fr.err_flag = 0;
    fr.argc = argc;
    fr.arg_off = 0;
    fr.nomultibyte = fn->opt_nomultibyte ? 1 : (!isset(MULTIBYTE));
    fr.break_cnt = 0;
    fr.cont_flag = 0;
    fr.fn = fn;
    fr.argv_ptr = argv_ptr;
    fr.argv_len = argv_len;
    fr.argv_asc = argv_asc;
    fr.mb_cache_len = 0;
    fr.mb_cache_width = 0;
    fr.idx_ptr = NULL;
    fr.idx_len = 0;
    fr.idx_cpos = 0;
    fr.idx_boff = 0;
    fr.idx_nomb = 0;

    fj_str_init(&fr.case_str);
    fj_str_init(&fr.tmp_str);
    fj_str_init(&fr.tmp_str2);
    fr.cond_live[0] = 0;
    fr.cond_live[1] = 0;

    if (fn->nints) memset(fr.ints_buf, 0, (size_t)fn->nints * sizeof(zlong));
    if (fn->nflts) memset(fr.flts_buf, 0, (size_t)fn->nflts * sizeof(double));
    for (i = 0; i < fn->nstrs; i++) fj_str_init(&fr.strs_buf[i]);
    for (i = 0; i < fn->narrs; i++) fj_arr_init(&fr.arrs_buf[i]);
    for (i = 0; i < fn->niters; i++) {
	fr.iters_buf[i].garr_snap = NULL;
	fr.iters_buf[i].garr_borrowed = NULL;
	fr.iters_buf[i].garr_len = 0;
	fr.iters_buf[i].nvals = 0;
    }

    fj_refresh_gpms(&fr);
    /* Bail out cleanly to Zsh interpreter if any referenced global became
     * an autoloaded or non-standard/special associative param after compile */
    for (i = 0; i < fn->ngpms; i++) {
	Param pm = fr.gpms[i];
	if (!pm) continue;
	if (pm->node.flags & PM_AUTOLOAD)
	    return 0;
	if (PM_TYPE(pm->node.flags) == PM_HASHED &&
	    (pm->gsu.h != &stdhash_gsu ||
	     (pm->node.flags & (PM_SPECIAL | PM_TIED | PM_LEFT | PM_RIGHT_B |
				PM_RIGHT_Z | PM_LOWER | PM_UPPER))))
	    return 0;
    }
    if (fn->ngavs) {
	for (i = 0; i < fn->ngavs; i++) {
	    Param pm = fr.gpms[fn->gav_gpm_idx[i]];
	    if (pm && !(pm->node.flags & (PM_UNSET | PM_AUTOLOAD)) &&
		PM_TYPE(pm->node.flags) == PM_HASHED)
		return 0;
	}
	fj_refresh_gavs(&fr);
    }

    fr.prev_frame = fj_active_frame;
    fr.argv_owned = NULL;
    fr.argv_owned_count = 0;
    fj_active_frame = &fr;

    if (nsigtrapped) {
	queue_signals();
	did_queue = 1;
    }
    fj_depth++;
    fn->active_count++;
    fn->code(&fr);
    fn->active_count--;
    fj_depth--;
    fj_active_frame = fr.prev_frame;

    if (did_queue) {
	if (fn->ngavs)
	    fj_flush_gavs(&fr);
	unqueue_signals();
    }

    if (exit_pending) {
	fr.ret_flag = 1;
	fr.ret_val = exit_val;
	fr.err_flag = 1;
    } else if (retflag) {
	fr.ret_flag = 1;
	fr.ret_val = lastval;
	retflag = 0;
	breaks = saved_breaks;
    }
    if (errflag)
	fr.err_flag = 1;

    /* Cleanup any heap-grown local strings/arrays/iterators */
    if (fr.argv_owned) {
	for (i = 0; i < fr.argv_owned_count; i++)
	    fj_free(fr.argv_owned[i]);
	fj_free(fr.argv_owned);
    }
    fj_str_free(&fr.case_str);
    fj_str_free(&fr.tmp_str);
    fj_str_free(&fr.tmp_str2);
    for (i = 0; i < fn->nstrs; i++) fj_str_free(&fr.strs_buf[i]);
    for (i = 0; i < fn->narrs; i++) fj_arr_free(&fr.arrs_buf[i]);
    for (i = 0; i < fn->niters; i++) {
	if (fr.iters_buf[i].garr_snap) {
	    for (k = 0; k < (int)fr.iters_buf[i].garr_len; k++)
		fj_free(fr.iters_buf[i].garr_snap[k]);
	    fj_free(fr.iters_buf[i].garr_snap);
	}
	for (k = 0; k < fr.iters_buf[i].nvals; k++)
	    fj_str_free(&fr.iters_buf[i].vals[k]);
    }

    if (exit_pending && fj_depth == 0 && locallevel <= forklevel && !in_exit_trap) {
	stopmsg = 1;
	zexit(exit_val, ZEXIT_NORMAL);
    }

    if (fr.err_flag)
	*ret_out = fr.ret_flag ? fr.ret_val : (fr.lastval ? fr.lastval : (lastval ? lastval : 1));
    else if (fr.ret_flag)
	*ret_out = fr.ret_val;
    else
	*ret_out = fr.lastval;

    return 1;
}

/* =========================================================================
 * Public Entry Points Hooked in Src/exec.c (execpline)
 * ========================================================================= */

/* Fast argument evaluator directly from wordcode (avoids LinkList + prefork + globlist!) */
static int
fj_eval_wc_arg(Eprog prog, wordcode wc,
	       char shortbuf[4], char numbuf[32],
	       const char **ptr_out, size_t *len_out, unsigned char *asc_out,
	       int *borrowed_out, const char **bname_out, size_t *bnlen_out)
{
    int htok = 0;
    const char *raw = fj_wc_rawstr(prog, wc, shortbuf, &htok);

    *borrowed_out = 0;
    *bname_out = NULL;
    *bnlen_out = 0;
    if (!htok) {
	size_t l = strlen(raw);
	*ptr_out = raw;
	*len_out = l;
	*asc_out = fj_check_plain_ascii(raw, l);
	return 1;
    }

    /* Fast empty quotes '' or "" */
    if ((raw[0] == Snull && raw[1] == Snull && raw[2] == '\0') ||
	(raw[0] == Dnull && raw[1] == Dnull && raw[2] == '\0')) {
	*ptr_out = "";
	*len_out = 0;
	*asc_out = 1;
	return 1;
    }

    /* Fast single-var / positional / quoted-var / array-elem via psh_peek_word_value_site */
    if (psh_peek_word_value_site(NULL, raw, NULL, ptr_out, len_out, numbuf)) {
	/* Note: if unquoted empty string, Zsh drops the empty word!
	 * Only accept unquoted non-empty or quoted (Dnull-wrapped)! */
	if (*len_out == 0 && raw[0] != Dnull && raw[0] != Snull)
	    return 0;
	if (*len_out > 0 && *ptr_out != numbuf) {
	    const char *p = raw;
	    if (*p == Dnull) p++;
	    if (*p == String || *p == Qstring) {
		p++;
		if (*p == Inbrace) p++;
		if ((unsigned char)(*p - '1') <= 8U &&
		    (p[1] == '\0' || p[1] == Dnull || p[1] == Outbrace)) {
		    /* Positional param $1..$9: caller's pparams cannot be freed by callee. */
		    *borrowed_out = 0;
		} else {
		    *borrowed_out = 1;
		    if (fj_is_ident_start((unsigned char)*p)) {
			const char *id = p;
			while (fj_is_ident_char((unsigned char)*p)) p++;
			if (*p == '\0' || *p == Dnull || *p == Outbrace) {
			    *bname_out = id;
			    *bnlen_out = (size_t)(p - id);
			}
		    }
		}
	    } else {
		*borrowed_out = 1;
	    }
	}
	*asc_out = (*len_out <= 64) ? fj_check_plain_ascii(*ptr_out, *len_out) : 0;
	return 1;
    }

    return 0;
}

/**/
int
psh_fjit_try_call_wc(Shfunc shf, Eprog prog, Wordcode cmdpc, int argc, int *ret_out)
{
    struct fj_func *fn;
    const char *aptrs[16];
    size_t alens[16];
    unsigned char aasc[16];
    char sbufs[16][4];
    char nbufs[16][32];
    struct fj_str abufs[16];
    unsigned abuf_mask = 0;
    int nargs = argc - 1;
    int i, ok, may_mutate_globals;

    if (nargs < 0 || nargs > 16 || !fj_env_eligible() || !fj_shfunc_eligible(shf))
	return 0;
    fn = fj_cache_lookup(shf->funcdef->prog, 0);
    if (!fn || fn->status != FJ_ST_COMPILED)
	return 0;

    may_mutate_globals = (fn->ngpms > 0 || fn->ncallsites > 0 || fn->ncoldsites > 0);
    for (i = 0; i < nargs; i++) {
	int borrowed = 0;
	const char *bname = NULL;
	size_t bnlen = 0;
	if (!fj_eval_wc_arg(prog, cmdpc[i + 2], sbufs[i], nbufs[i],
			    &aptrs[i], &alens[i], &aasc[i],
			    &borrowed, &bname, &bnlen)) {
	    while (abuf_mask) {
		int k = __builtin_ctz(abuf_mask);
		abuf_mask &= abuf_mask - 1;
		fj_str_free(&abufs[k]);
	    }
	    return 0; /* fall through to prefork + psh_fjit_try_call_list */
	}
	if (borrowed && may_mutate_globals &&
	    (alens[i] < FJ_SSO_CAP || !bname ||
	     fj_fn_writes_global_name(fn, bname, bnlen))) {
	    fj_str_init(&abufs[i]);
	    fj_str_set_raw(&abufs[i], aptrs[i], alens[i], aasc[i]);
	    aptrs[i] = abufs[i].ptr;
	    abuf_mask |= (1U << i);
	}
    }

    /* Update $_ just like execpline */
    if (nargs > 0) {
	if (aptrs[nargs - 1][alens[nargs - 1]] == '\0')
	    setunderscore((char *)aptrs[nargs - 1]);
	else {
	    pushheap();
	    setunderscore(dupstrpfx(aptrs[nargs - 1], alens[nargs - 1]));
	    popheap();
	}
    } else {
	setunderscore(shf->node.nam ? shf->node.nam : "");
    }

    ok = fj_exec_compiled(fn, aptrs, alens, aasc, nargs, ret_out);
    while (abuf_mask) {
	int k = __builtin_ctz(abuf_mask);
	abuf_mask &= abuf_mask - 1;
	fj_str_free(&abufs[k]);
    }
    return ok;
}

/**/
int
psh_fjit_try_call_list(Shfunc shf, LinkList args, int *ret_out)
{
    struct fj_func *fn;
    const char *s_ptrs[32];
    size_t s_lens[32];
    unsigned char s_asc[32];
    const char **aptrs = s_ptrs;
    size_t *alens = s_lens;
    unsigned char *aasc = s_asc;
    LinkNode ln;
    int nargs = 0, i = 0, ok;

    if (!fj_env_eligible())
	return 0;
    fn = fj_get_or_compile(shf);
    if (!fn)
	return 0;

    if (args && nonempty(args)) {
	/* Skip node 0 (command name) */
	for (ln = nextnode(firstnode(args)); ln; incnode(ln))
	    nargs++;
	if (nargs > 32) {
	    aptrs = (const char **)malloc((size_t)nargs * sizeof(char *));
	    alens = (size_t *)malloc((size_t)nargs * sizeof(size_t));
	    aasc = (unsigned char *)malloc((size_t)nargs);
	}
	for (ln = nextnode(firstnode(args)); ln; incnode(ln)) {
	    const char *s = (const char *)getdata(ln);
	    size_t l = s ? strlen(s) : 0;
	    aptrs[i] = s ? s : "";
	    alens[i] = l;
	    aasc[i] = (l <= 64) ? fj_check_plain_ascii(aptrs[i], l) : 0;
	    i++;
	}
    }

    ok = fj_exec_compiled(fn, aptrs, alens, aasc, nargs, ret_out);
    if (nargs > 32) {
	free(aptrs);
	free(alens);
	free(aasc);
    }
    return ok;
}

/**/
void
psh_fjit_invalidate(void)
{
    int i;
    for (i = 0; i < FJ_CACHE_SIZE; i++) {
	if (fj_cache[i].status != FJ_ST_EMPTY && fj_cache[i].active_count == 0)
	    fj_func_free_pools(&fj_cache[i]);
    }
    for (i = 0; i < 4; i++) {
	free(fj_pat_cache[i].pat_str);
	fj_pat_cache[i].pat_str = NULL;
	if (fj_pat_cache[i].prog) {
	    freepatprog(fj_pat_cache[i].prog);
	    fj_pat_cache[i].prog = NULL;
	}
    }
}

#else /* !PSH_HAVE_X64_JIT */

/**/
int
psh_fjit_try_call_wc(UNUSED(Shfunc shf), UNUSED(Eprog prog),
		     UNUSED(Wordcode cmdpc), UNUSED(int argc),
		     UNUSED(int *ret_out))
{
    return 0;
}

/**/
int
psh_fjit_try_call_list(UNUSED(Shfunc shf), UNUSED(LinkList args),
		       UNUSED(int *ret_out))
{
    return 0;
}

/**/
void
psh_fjit_invalidate(void)
{
}

#endif /* PSH_HAVE_X64_JIT */
