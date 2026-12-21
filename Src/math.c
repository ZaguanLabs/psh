/*
 * math.c - mathematical expression evaluation
 *
 * This file is part of zsh, the Z shell.
 *
 * Copyright (c) 1992-1997 Paul Falstad
 * All rights reserved.
 *
 * Permission is hereby granted, without written agreement and without
 * license or royalty fees, to use, copy, modify, and distribute this
 * software and to distribute modified versions of this software for any
 * purpose, provided that the above copyright notice and the following
 * two paragraphs appear in all copies of this software.
 *
 * In no event shall Paul Falstad or the Zsh Development Group be liable
 * to any party for direct, indirect, special, incidental, or consequential
 * damages arising out of the use of this software and its documentation,
 * even if Paul Falstad and the Zsh Development Group have been advised of
 * the possibility of such damage.
 *
 * Paul Falstad and the Zsh Development Group specifically disclaim any
 * warranties, including, but not limited to, the implied warranties of
 * merchantability and fitness for a particular purpose.  The software
 * provided hereunder is on an "as is" basis, and Paul Falstad and the
 * Zsh Development Group have no obligation to provide maintenance,
 * support, updates, enhancements, or modifications.
 *
 */

struct mathvalue;

#include "zsh.mdh"
#include "math.pro"
#include "psh_pow10_table.h"
#include "psh_jit.h"

#include <math.h>
#include <fenv.h>
#if defined(__linux__) && defined(HAVE_DLOPEN) && defined(HAVE_DLFCN_H)
# include <dlfcn.h>
# define PSH_LAZY_LIBM 1
#endif

#if defined(__x86_64__) && defined(__SSE2__) && defined(FE_TONEAREST) && \
    defined(FE_DOWNWARD) && defined(FE_UPWARD) && defined(FE_TOWARDZERO) && \
    defined(FE_ALL_EXCEPT)
static inline int
psh_fegetround(void)
{
    unsigned int mxcsr;
    __asm__ volatile ("stmxcsr %0" : "=m" (mxcsr));
    return (int)((mxcsr >> 3) & 0xc00U);
}

static inline int
psh_fetestexcept(int excepts)
{
    unsigned short sw;
    unsigned int mxcsr;
    __asm__ volatile ("fnstsw %0; stmxcsr %1" : "=m" (sw), "=m" (mxcsr));
    return (int)(((unsigned int)sw | mxcsr) &
		 (unsigned int)(excepts & FE_ALL_EXCEPT));
}
#else
# define psh_fegetround() fegetround()
# define psh_fetestexcept(e) fetestexcept(e)
#endif

#ifdef PSH_LAZY_LIBM
typedef double (*psh_libm_dd_fn)(double, double);
static void *psh_libm_handle;
static psh_libm_dd_fn psh_libm_fmod_fn;
static psh_libm_dd_fn psh_libm_pow_fn;

static void
psh_ensure_libm(void)
{
    if (psh_libm_handle)
	return;
    psh_libm_handle = dlopen("libm.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!psh_libm_handle)
	psh_libm_handle = dlopen("libm.so", RTLD_LAZY | RTLD_LOCAL);
    if (psh_libm_handle) {
	psh_libm_fmod_fn = (psh_libm_dd_fn)dlsym(psh_libm_handle, "fmod");
	psh_libm_pow_fn = (psh_libm_dd_fn)dlsym(psh_libm_handle, "pow");
    }
}

static double
psh_fmod(double a, double b)
{
    if (!psh_libm_fmod_fn)
	psh_ensure_libm();
    if (psh_libm_fmod_fn)
	return psh_libm_fmod_fn(a, b);
    return 0.0 / 0.0;
}

static double
psh_pow(double a, double b)
{
    if (!psh_libm_pow_fn)
	psh_ensure_libm();
    if (psh_libm_pow_fn)
	return psh_libm_pow_fn(a, b);
    return 0.0 / 0.0;
}
#else
# define psh_fmod(a, b) fmod((a), (b))
# define psh_pow(a, b) pow((a), (b))
#endif

/**/
double
psh_math_fmod(double a, double b)
{
    return psh_fmod(a, b);
}

/**/
double
psh_math_pow(double a, double b)
{
    return psh_pow(a, b);
}

/* nonzero means we are not evaluating, just parsing */
 
/**/
int noeval;
 
/* integer zero */

/**/
mod_export mnumber zero_mnumber;

/*
 * The last value we computed:  note this isn't cleared
 * until the next computation, unlike yyval.
 * Everything else is saved and returned to allow recursive calls.
 */
/**/
mnumber lastmathval;

/* last input base we used */

/**/
int lastbase;
 
static char *ptr;

static mnumber yyval;
static char *yylval;
static int yylval_len;

#define MAX_MLEVEL 256

static int mlevel = 0;

/* Retain an immutable conversion locale for the life of the process. */
#if defined(USE_LOCALE) && defined(HAVE_MATH_STRTOD_L)
#define PSH_MATH_LOCALE_OBJECT 1
static locale_t math_c_locale;
#endif

/* != 0 means recognize unary plus, minus, etc. */

static int unary = 1;

/* LR = left-to-right associativity *
 * RL = right-to-left associativity *
 * BOOL = short-circuiting boolean   */

#define LR   0x0000
#define RL   0x0001
#define BOOL 0x0002

#define MTYPE(x)  ((x) & 3)

/*
 * OP_A2    2 arguments
 * OP_A2IR  2 arguments, return integer
 * OP_A2IO  2 arguments, must be integer, return integer
 * OP_E2    2 arguments with assignment
 * OP_E2IO  2 arguments with assignment, must be integer, return integer
 * OP_OP    None of the above, but occurs where we are expecting an operator
 *          rather than an operand.
 * OP_OPF   Followed by an operator, not an operand.
 *
 * OP_A2*, OP_E2*, OP_OP*:
 *   Occur when we need an operator; the next object must be an operand,
 *   unless OP_OPF is also supplied.
 *
 * Others:
 *   Occur when we need an operand; the next object must also be an operand,
 *   unless OP_OPF is also supplied.
 */
#define OP_A2   0x0004
#define OP_A2IR 0x0008
#define OP_A2IO 0x0010
#define OP_E2   0x0020
#define OP_E2IO 0x0040
#define OP_OP   0x0080
#define OP_OPF  0x0100

#define M_INPAR 0
#define M_OUTPAR 1
#define NOT 2
#define COMP 3
#define POSTPLUS 4
#define POSTMINUS 5
#define UPLUS 6
#define UMINUS 7
#define AND 8
#define XOR 9
#define OR 10
#define MUL 11
#define DIV 12
#define MOD 13
#define PLUS 14
#define MINUS 15
#define SHLEFT 16
#define SHRIGHT 17
#define LES 18
#define LEQ 19
#define GRE 20
#define GEQ 21
#define DEQ 22
#define NEQ 23
#define DAND 24
#define DOR 25
#define DXOR 26
#define QUEST 27
#define COLON 28
#define EQ 29
#define PLUSEQ 30
#define MINUSEQ 31
#define MULEQ 32
#define DIVEQ 33
#define MODEQ 34
#define ANDEQ 35
#define XOREQ 36
#define OREQ 37
#define SHLEFTEQ 38
#define SHRIGHTEQ 39
#define DANDEQ 40
#define DOREQ 41
#define DXOREQ 42
#define COMMA 43
#define EOI 44
#define PREPLUS 45
#define PREMINUS 46
#define NUM 47
#define ID 48
#define POWER 49
#define CID 50
#define POWEREQ 51
#define FUNC 52
#define TOKCOUNT 53

/*
 * Operator precedences: in reverse order, i.e. lower number, high precedence.
 * These are the C precedences.
 *
 * 0   Non-operators: NUM (numeric constant), ID (identifier),
 *                    CID (identifier with '#'), FUNC (math function)
 * 1   Opening parenthesis: M_INPAR '('  (for convenience, not an operator)
 * 2   Unary operators: PREPLUS/POSTPLUS '++', PREMINUS/POSTMINUS '--',
 *                      NOT '!', COMP '~', UPLUS '+', UMINUS '-'
 * 3   POWER '**' (not in C but at high precedence in Perl)
 * 4   MUL '*', DIV '/', MOD '%'
 * 5   PLUS '+', MINUS '-'
 * 6   SHLEFT '<<', SHRIGHT '>>'
 * 7   GRE '>', 'GEQ' '>=', LES '<', LEQ '<='
 * 8   DEQ '==', NEQ '!='
 * 9   AND '&'
 * 10  XOR '^'
 * 11  OR  '|'
 * 12  DAND '&&'
 * 13  DXOR '^^' (not in C)
 * 14  DOR '||'
 * 15  QUEST '?'
 * 16  COLON ':'
 * 17  EQ '=', PLUSEQ '+=', MINUSEQ '-=', MULEQ '*=', DIVEQ '/=',
 *     MODEQ '%=', ANDEQ '&=', XOREQ '^=', OREQ '|=',
 *     SHFLEFTEQ '<<=', SHRIGHTEQ '>>=', DANDEQ '&&=', DOREQ '||=',
 *     DXOREQ '^^='
 * 18 COMMA ','
 * 137 M_OUTPAR ')' (for convenience, not an operator)
 * 200 EOI (end of input:  for convenience, not an operator)
 */
static int c_prec[TOKCOUNT] =
{
/*        M_INPAR   M_OUTPAR     NOT       COMP     POSTPLUS */
/*  0 */     1,       137,        2,        2,         2,
/*        POSTMINUS   UPLUS     UMINUS     AND        XOR    */
/*  5 */     2,         2,        2,        9,        10,
/*          OR         MUL       DIV       MOD       PLUS    */
/* 10 */    11,         4,        4,        4,         5,
/*         MINUS      SHLEFT   SHRIGHT     LES        LEQ    */
/* 15 */     5,         6,        6,        7,         7,
/*          GRE        GEQ       DEQ       NEQ       DAND    */
/* 20 */     7,         7,        8,        8,        12,
/*          DOR        DXOR     QUEST     COLON       EQ     */
/* 25 */    14,        13,       15,       16,        17,
/*         PLUSEQ    MINUSEQ    MULEQ     DIVEQ      MODEQ   */
/* 30 */    17,        17,       17,       17,        17,
/*         ANDEQ      XOREQ     OREQ    SHLEFTEQ   SHRIGHTEQ */
/* 35 */    17,        17,       17,       17,        17,
/*        DANDEQ      DOREQ    DXOREQ    COMMA       EOI     */
/* 40 */    17,        17,       17,       18,       200,
/*       PREPLUS    PREMINUS     NUM        ID       POWER   */
/* 45 */     2,         2,        0,        0,         3,
/*          CID      POWEREQ     FUNC  */
/* 50 */     0,        17,        0
};

/*
 * Operator precedences: in reverse order, i.e. lower number, high precedence.
 * These are the default zsh precedences.
 *
 * 0   Non-operators: NUM (numeric constant), ID (identifier),
 *                    CID (identifier with '#'), FUNC (math function)
 * 1   Opening parenthesis: M_INPAR '('  (for convenience, not an operator)
 * 2   Unary operators: PREPLUS/POSTPLUS '++', PREMINUS/POSTMINUS '--',
 *                      NOT '!', COMP '~', UPLUS '+', UMINUS '-' 
 * 3   SHLEFT '<<', SHRIGHT '>>'
 * 4   AND '&'
 * 5   XOR '^'
 * 6   OR  '|'
 * 7   POWER '**' (not in C but at high precedence in Perl)
 * 8   MUL '*', DIV '/', MOD '%'
 * 9   PLUS '+', MINUS '-'
 * 10  GRE '>', 'GEQ' '>=', LES '<', LEQ '<='
 * 11  DEQ '==', NEQ '!='
 * 12  DAND '&&'
 * 13  DOR '||', DXOR '^^' (not in C)
 * 14  QUEST '?'
 * 15  COLON ':'
 * 16  EQ '=', PLUSEQ '+=', MINUSEQ '-=', MULEQ '*=', DIVEQ '/=',
 *     MODEQ '%=', ANDEQ '&=', XOREQ '^=', OREQ '|=',
 *     SHFLEFTEQ '<<=', SHRIGHTEQ '>>=', DANDEQ '&&=', DOREQ '||=',
 *     DXOREQ '^^='
 * 17 COMMA ','
 * 137 M_OUTPAR ')' (for convenience, not an operator)
 * 200 EOI (end of input:  for convenience, not an operator)
 */
static int z_prec[TOKCOUNT] =
{
/*        M_INPAR   M_OUTPAR     NOT       COMP     POSTPLUS */
/*  0 */     1,       137,        2,        2,         2,
/*        POSTMINUS   UPLUS     UMINUS     AND        XOR    */
/*  5 */     2,         2,        2,        4,         5,
/*          OR         MUL       DIV       MOD       PLUS    */
/* 10 */     6,         8,        8,        8,         9,
/*         MINUS      SHLEFT   SHRIGHT     LES        LEQ    */
/* 15 */     9,         3,        3,       10,        10,
/*          GRE        GEQ       DEQ       NEQ       DAND    */
/* 20 */    10,        10,       11,       11,        12,
/*          DOR        DXOR     QUEST     COLON       EQ     */
/* 25 */    13,        13,       14,       15,        16,
/*         PLUSEQ    MINUSEQ    MULEQ     DIVEQ      MODEQ   */
/* 30 */    16,        16,       16,       16,        16,
/*         ANDEQ      XOREQ     OREQ    SHLEFTEQ   SHRIGHTEQ */
/* 35 */    16,        16,       16,       16,        16,
/*        DANDEQ      DOREQ    DXOREQ    COMMA       EOI     */
/* 40 */    16,        16,       16,       17,       200,
/*       PREPLUS    PREMINUS     NUM        ID       POWER   */
/* 45 */     2,         2,        0,        0,         7,
/*          CID      POWEREQ     FUNC  */
/* 50 */     0,        16,        0
};

/* Option-selectable preference table */
static int *prec;

/*
 * Precedences for top and argument evaluation.  Careful:
 * prec needs to be set before we use these.
 */
#define TOPPREC (prec[COMMA]+1)
#define ARGPREC (prec[COMMA]-1)

static int type[TOKCOUNT] =
{
/*  0 */  LR, LR|OP_OP|OP_OPF, RL, RL, RL|OP_OP|OP_OPF,
/*  5 */  RL|OP_OP|OP_OPF, RL, RL, LR|OP_A2IO, LR|OP_A2IO,
/* 10 */  LR|OP_A2IO, LR|OP_A2, LR|OP_A2, LR|OP_A2, LR|OP_A2,
/* 15 */  LR|OP_A2, LR|OP_A2IO, LR|OP_A2IO, LR|OP_A2IR, LR|OP_A2IR,
/* 20 */  LR|OP_A2IR, LR|OP_A2IR, LR|OP_A2IR, LR|OP_A2IR, BOOL|OP_A2IO,
/* 25 */  BOOL|OP_A2IO, LR|OP_A2IO, RL|OP_OP, RL|OP_OP, RL|OP_E2,
/* 30 */  RL|OP_E2, RL|OP_E2, RL|OP_E2, RL|OP_E2, RL|OP_E2,
/* 35 */  RL|OP_E2IO, RL|OP_E2IO, RL|OP_E2IO, RL|OP_E2IO, RL|OP_E2IO,
/* 40 */  BOOL|OP_E2IO, BOOL|OP_E2IO, RL|OP_A2IO, RL|OP_A2, RL|OP_OP,
/* 45 */  RL, RL, LR|OP_OPF, LR|OP_OPF, RL|OP_A2,
/* 50 */  LR|OP_OPF, RL|OP_E2, LR|OP_OPF
};

/* the value stack */

#define STACKSZ 100
static int mtok;			/* last token */
static int sp = -1;			/* stack pointer */

struct mathvalue {
    /*
     * If we need to get a variable, this is the string to be passed
     * to the parameter code.  It may include a subscript.
     * When lval_len > 0, lval borrows a plain ASCII identifier slice
     * of length lval_len directly from the math expression buffer.
     */
    char *lval;
    /*
     * If this is not zero, we've retrieved a variable and this
     * stores a reference to it.
     */
    Value pval;
    Param cached_pm;
    mnumber val;
    int lval_len;
};

static struct mathvalue *stack;

/* The same field list drives recursive saves and restores. Keep the flat
 * locals below: grouping them into a C object can enlarge each recursive
 * frame. mtok belongs to the entry-point wrappers; lastmathval and output
 * radix/underscore settings deliberately remain result channels. */
#define MATH_EVAL_SAVE_FIELDS(APPLY) \
    APPLY(lastbase, xlastbase) \
    APPLY(noeval, xnoeval) \
    APPLY(unary, xunary) \
    APPLY(ptr, xptr) \
    APPLY(yyval, xyyval) \
    APPLY(yylval, xyylval) \
    APPLY(yylval_len, xyylval_len) \
    APPLY(sp, xsp) \
    APPLY(stack, xstack) \
    APPLY(prec, xprec)
#define SAVE_MATH_FIELD(active, saved) saved = active;
#define RESTORE_MATH_FIELD(active, saved) active = saved;

enum prec_type {
    /* Evaluating a top-level expression */
    MPREC_TOP,
    /* Evaluating a function argument */
    MPREC_ARG
};

/* Parse a plain decimal integer string (optional '-' + 1..18 digits, no
 * leading zero under OCTALZEROES, no spaces/radix/float chars) without
 * invoking recursive matheval(). Returns 1 on match, 0 to fall back. */
static inline int
math_parse_plain_decimal(const char *sv, zlong *out)
{
    int neg = 0;
    unsigned char c;
    zulong acc;
    int digits;

    if (*sv == '-') {
	neg = 1;
	sv++;
    }
    c = (unsigned char)*sv;
    if ((unsigned char)(c - '0') > 9U)
	return 0;
    if (c == '0') {
	if (neg || sv[1] != '\0')
	    return 0;
	*out = 0;
	return 1;
    }
    acc = (zulong)(c - '0');
    digits = 1;
    sv++;
    while ((unsigned char)(*sv - '0') <= 9U && digits < 18) {
	acc = acc * 10 + (zulong)(*sv - '0');
	sv++;
	digits++;
    }
    if (*sv != '\0')
	return 0;
    *out = neg ? -(zlong)acc : (zlong)acc;
    return 1;
}

/*
 * Bounded static-BSS bytecode cache for repeated pure-integer arithmetic
 * expressions with plain ASCII identifiers.  Any float, subscript, function,
 * radix, option edge case, unset/readonly/non-integer write, or division by
 * zero falls back cleanly to mathevall() without side effects.
 */
#define MBC_SMALL_CACHE_SIZE  256
#define MBC_SMALL_SRC         80
#define MBC_SMALL_VARS        12
#define MBC_SMALL_VARBUF      96
#define MBC_SMALL_CONSTS      12
#define MBC_SMALL_OPS         48

#define MBC_LARGE_CACHE_SIZE  64
#define MBC_LARGE_SRC         384
#define MBC_LARGE_VARS        16
#define MBC_LARGE_VARBUF      128
#define MBC_LARGE_CONSTS      32
#define MBC_LARGE_OPS         192

#define MBC_MAX_VARS          MBC_LARGE_VARS
#define MBC_STACK_SZ          32

static unsigned char mbc_bad_char[256];
static int mbc_table_ready;

#ifdef __GNUC__
#define PSH_COLD_NOINLINE __attribute__((cold, noinline))
#else
#define PSH_COLD_NOINLINE
#endif

static void PSH_COLD_NOINLINE
mbc_init_table(void)
{
    int i;
    static const char allowed[] =
	"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_"
	" \t\n\"+-*/%&|^~!<>=?:,().[]";
    memset(mbc_bad_char, 1, sizeof(mbc_bad_char));
    mbc_bad_char[0] = 0;
    for (i = 0; allowed[i]; i++)
	mbc_bad_char[(unsigned char)allowed[i]] = 0;
    mbc_bad_char[(unsigned char)Dash] = 0;
    mbc_bad_char[(unsigned char)Dnull] = 0;
    mbc_table_ready = 1;
}

#define MBC_F_HAS_WRITE       (1U << 0)
#define MBC_F_SAFE_SINGLE_END (1U << 1)
#define MBC_F_HAS_DIV         (1U << 2)
#define MBC_F_HAS_BRANCH      (1U << 3)
#define MBC_F_HAS_COMMA       (1U << 4)
#define MBC_F_MIXED           (1U << 5)
#define MBC_F_FROUND_NEAREST  (1U << 6)
#define MBC_F_HAS_BITOP       (1U << 7)
#define MBC_F_HAS_ARR         (1U << 8)
#define MBC_F_HAS_FUNC        (1U << 9)

#define MBC_TOK_BAD    (-1)
#define MBC_TOK_ARR    100
#define MBC_TOK_RBRACK 101
#define MBC_TOK_CALL   102
#define MBC_OP(op, arg) ((unsigned short)(((unsigned)(op) << 8) | ((unsigned)(arg) & 0xffU)))

struct mbc_hdr {
    unsigned hash;
    unsigned const_fmask;
    unsigned short src_len;
    unsigned short write_mask;
    unsigned short arr_mask;
    unsigned short func_mask;
    unsigned short flags;
    unsigned char cprec;
    unsigned char valid;	/* 0=empty, 1=compiled, 2=non-compilable */
    unsigned char nvars;
    unsigned char nconsts;
    unsigned char nops;
    unsigned char param_mode; /* 1=int VM, 2=mixed VM */
    int param_level;
    unsigned long epoch;
    unsigned long param_gen;
};

static unsigned long mbc_slot_epoch_counter = 1;

#define MBC_SITE_CACHE_SIZE 512
#define MBC_TIER_NONE  0
#define MBC_TIER_SMALL 1
#define MBC_TIER_LARGE 2
#define MBC_TIER_NEG   3

struct mbc_site_entry {
    Wordcode site;
    unsigned long gen;
    unsigned long bc_epoch;
    unsigned char cprec;
    unsigned char tier;
    unsigned char slot;
};

static void * PSH_COLD_NOINLINE
psh_lazy_calloc(size_t nmemb, size_t size)
{
    int saved_errno = errno;
    void *p;
    queue_signals();
    p = calloc(nmemb, size);
    unqueue_signals();
    errno = saved_errno;
    return p;
}

static struct mbc_site_entry *mbc_site_cache;

static inline unsigned
mbc_site_index(Wordcode site)
{
    uintptr_t p = (uintptr_t)site;
    return (unsigned)((p >> 2) ^ (p >> 10)) & (MBC_SITE_CACHE_SIZE - 1);
}

struct math_bc_small {
    struct mbc_hdr h;
    char src[MBC_SMALL_SRC];
    char var_buf[MBC_SMALL_VARBUF];
    unsigned char var_off[MBC_SMALL_VARS];
    unsigned var_hash[MBC_SMALL_VARS];
    Param pms[MBC_SMALL_VARS];
    union mbc_const consts[MBC_SMALL_CONSTS];
    unsigned short ops[MBC_SMALL_OPS + 1];
};

struct math_bc_large {
    struct mbc_hdr h;
    char src[MBC_LARGE_SRC];
    char var_buf[MBC_LARGE_VARBUF];
    unsigned char var_off[MBC_LARGE_VARS];
    unsigned var_hash[MBC_LARGE_VARS];
    Param pms[MBC_LARGE_VARS];
    union mbc_const consts[MBC_LARGE_CONSTS];
    unsigned short ops[MBC_LARGE_OPS + 1];
};

struct mbc_view {
    struct mbc_hdr *h;
    char *src;
    char *var_buf;
    unsigned char *var_off;
    unsigned *var_hash;
    Param *pms;
    union mbc_const *consts;
    unsigned short *ops;
    unsigned short max_vars;
    unsigned short max_varbuf;
    unsigned short max_consts;
    unsigned short max_ops;
};

static struct math_bc_small *mbc_small;
static struct math_bc_large *mbc_large;
static unsigned char mbc_small_victim[MBC_SMALL_CACHE_SIZE >> 1];
static unsigned char mbc_large_victim[MBC_LARGE_CACHE_SIZE >> 1];

struct mbc_compile_ctx {
    struct mbc_view *vw;
    const int *ptab;
    const char *p;
    int tok;
    int unary;
    int tok_var;
    int tok_is_float;
    zlong tok_val;
    double tok_fval;
    unsigned char var_used;
    unsigned char write_count;
    unsigned short scalar_mask;
    short last_write_op;
    int failed;
};

static int psh_fast_parse_ufloat(const char **pp, double *out,
				 int *round_sensitive);

static inline int
math_lex_plain_float(const char **pp, double *out)
{
    int rs = 0;
    return psh_fast_parse_ufloat(pp, out, &rs);
}

static int
mbc_emit(struct mbc_compile_ctx *ctx, unsigned op_code, unsigned arg)
{
    struct mbc_view *vw = ctx->vw;
    struct mbc_hdr *h = vw->h;
    if (h->nops >= vw->max_ops) {
	ctx->failed = 1;
	return -1;
    }
    vw->ops[h->nops] = MBC_OP(op_code, arg);
    return (int)(h->nops++);
}

static int
mbc_add_const(struct mbc_compile_ctx *ctx, zlong val)
{
    struct mbc_view *vw = ctx->vw;
    struct mbc_hdr *h = vw->h;
    int i;
    for (i = 0; i < (int)h->nconsts; i++)
	if (!(h->const_fmask & (1U << i)) && vw->consts[i].l == val)
	    return i;
    if (h->nconsts >= vw->max_consts) {
	ctx->failed = 1;
	return -1;
    }
    vw->consts[h->nconsts].l = val;
    return (int)(h->nconsts++);
}

static int
mbc_add_fconst(struct mbc_compile_ctx *ctx, double val)
{
    struct mbc_view *vw = ctx->vw;
    struct mbc_hdr *h = vw->h;
    int i;
    for (i = 0; i < (int)h->nconsts; i++)
	if ((h->const_fmask & (1U << i)) &&
	    memcmp(&vw->consts[i].d, &val, sizeof(double)) == 0)
	    return i;
    if (h->nconsts >= vw->max_consts) {
	ctx->failed = 1;
	return -1;
    }
    h->const_fmask |= (1U << h->nconsts);
    vw->consts[h->nconsts].d = val;
    return (int)(h->nconsts++);
}

static int
mbc_add_var(struct mbc_compile_ctx *ctx, const char *start, size_t len)
{
    struct mbc_view *vw = ctx->vw;
    struct mbc_hdr *h = vw->h;
    int i;
    unsigned hv = 0;
    size_t k;

    if (len == 0 || len >= 32) {
	ctx->failed = 1;
	return -1;
    }
    for (k = 0; k < len; k++)
	hv += (hv << 5) + (unsigned char)start[k];
    for (i = 0; i < (int)h->nvars; i++) {
	if (vw->var_hash[i] == hv) {
	    const char *existing = vw->var_buf + vw->var_off[i];
	    if (memcmp(existing, start, len) == 0 && existing[len] == '\0')
		return i;
	}
    }
    if (h->nvars >= vw->max_vars ||
	(size_t)ctx->var_used + len + 1 > vw->max_varbuf) {
	ctx->failed = 1;
	return -1;
    }
    i = (int)(h->nvars++);
    vw->var_off[i] = ctx->var_used;
    vw->var_hash[i] = hv;
    memcpy(vw->var_buf + ctx->var_used, start, len);
    vw->var_buf[ctx->var_used + len] = '\0';
    ctx->var_used = (unsigned char)(ctx->var_used + len + 1);
    return i;
}

static int
mbc_lex_decimal(const char **pp, zlong *out)
{
    const char *p = *pp;
    unsigned char c = (unsigned char)*p;
    if ((unsigned char)(c - '0') > 9U)
	return 0;
    if (c == '0') {
	unsigned char c1 = (unsigned char)p[1];
	if (c1 == 'x' || c1 == 'X' || c1 == 'b' || c1 == 'B' ||
	    c1 == '.' || c1 == 'e' || c1 == 'E' || c1 == '#' ||
	    c1 == '_' || (unsigned char)(c1 - '0') <= 9U)
	    return 0;
	*pp = p + 1;
	*out = 0;
	return 1;
    } else {
	zulong acc = (zulong)(c - '0');
	int digits = 1;
	p++;
	while ((unsigned char)(*p - '0') <= 9U && digits < 18) {
	    acc = acc * 10 + (zulong)(*p - '0');
	    p++;
	    digits++;
	}
	if (*p == '.' || *p == 'e' || *p == 'E' || *p == '#' ||
	    *p == '_' || (unsigned char)(*p - '0') <= 9U)
	    return 0;
	*pp = p;
	*out = (zlong)acc;
	return 1;
    }
}

static int
mbc_lex_float(const char **pp, double *out, int *round_sensitive)
{
    return psh_fast_parse_ufloat(pp, out, round_sensitive);
}

static void
mbc_next(struct mbc_compile_ctx *ctx)
{
    const char *p = ctx->p;
    int tok = MBC_TOK_BAD;

    ctx->tok_is_float = 0;
    if (ctx->failed) {
	ctx->tok = MBC_TOK_BAD;
	return;
    }
    for (;;) {
	char ch = *p++;
	switch (ch) {
	case ' ':
	case '\t':
	case '\n':
	case '"':
	case Dnull:
	    continue;
	case '+':
	    if (*p == '+') {
		p++;
		tok = ctx->unary ? PREPLUS : POSTPLUS;
	    } else if (*p == '=') {
		p++;
		tok = PLUSEQ;
	    } else {
		tok = ctx->unary ? UPLUS : PLUS;
	    }
	    break;
	case '-':
	case Dash:
	    if (IS_DASH(*p)) {
		p++;
		tok = ctx->unary ? PREMINUS : POSTMINUS;
	    } else if (*p == '=') {
		p++;
		tok = MINUSEQ;
	    } else if (ctx->unary) {
		if ((unsigned char)(*p - '0') <= 9U || *p == '.') {
		    zlong v;
		    double dv;
		    int rs = 0;
		    if (*p != '.' && mbc_lex_decimal(&p, &v)) {
			ctx->tok_val = -v;
			ctx->tok_is_float = 0;
			tok = NUM;
		    } else if (mbc_lex_float(&p, &dv, &rs)) {
			ctx->tok_fval = -dv;
			ctx->tok_is_float = 1;
			ctx->vw->h->flags |= MBC_F_MIXED;
			if (rs)
			    ctx->vw->h->flags |= MBC_F_FROUND_NEAREST;
			tok = NUM;
		    } else {
			ctx->failed = 1;
			ctx->tok = MBC_TOK_BAD;
			return;
		    }
		} else {
		    tok = UMINUS;
		}
	    } else {
		tok = MINUS;
	    }
	    break;
	case '(':
	    tok = M_INPAR;
	    break;
	case ')':
	    tok = M_OUTPAR;
	    break;
	case ']':
	    tok = MBC_TOK_RBRACK;
	    break;
	case '!':
	    if (*p == '=') { p++; tok = NEQ; }
	    else tok = NOT;
	    break;
	case '~':
	    tok = COMP;
	    break;
	case '&':
	    if (*p == '&') {
		if (*++p == '=') { tok = MBC_TOK_BAD; break; }
		tok = DAND;
	    } else if (*p == '=') {
		p++;
		tok = ANDEQ;
	    } else {
		tok = AND;
	    }
	    break;
	case '|':
	    if (*p == '|') {
		if (*++p == '=') { tok = MBC_TOK_BAD; break; }
		tok = DOR;
	    } else if (*p == '=') {
		p++;
		tok = OREQ;
	    } else {
		tok = OR;
	    }
	    break;
	case '^':
	    if (*p == '^') {
		if (*++p == '=') { tok = MBC_TOK_BAD; break; }
		tok = DXOR;
	    } else if (*p == '=') {
		p++;
		tok = XOREQ;
	    } else {
		tok = XOR;
	    }
	    break;
	case '*':
	    if (*p == '*') {
		if (*++p == '=') { tok = MBC_TOK_BAD; break; }
		tok = POWER;
	    } else if (*p == '=') {
		p++;
		tok = MULEQ;
	    } else {
		tok = MUL;
	    }
	    break;
	case '/':
	    if (*p == '=') { p++; tok = DIVEQ; }
	    else tok = DIV;
	    break;
	case '%':
	    if (*p == '=') { p++; tok = MODEQ; }
	    else tok = MOD;
	    break;
	case '<':
	    if (*p == '<') {
		if (*++p == '=') { p++; tok = SHLEFTEQ; }
		else tok = SHLEFT;
	    } else if (*p == '=') {
		p++;
		tok = LEQ;
	    } else {
		tok = LES;
	    }
	    break;
	case '>':
	    if (*p == '>') {
		if (*++p == '=') { p++; tok = SHRIGHTEQ; }
		else tok = SHRIGHT;
	    } else if (*p == '=') {
		p++;
		tok = GEQ;
	    } else {
		tok = GRE;
	    }
	    break;
	case '=':
	    if (*p == '=') { p++; tok = DEQ; }
	    else tok = EQ;
	    break;
	case '?':
	    tok = ctx->unary ? MBC_TOK_BAD : QUEST;
	    break;
	case ':':
	    tok = COLON;
	    break;
	case ',':
	    tok = COMMA;
	    break;
	case '\0':
	    p--;
	    tok = EOI;
	    break;
	default:
	    p--;
	    if ((unsigned char)(*p - '0') <= 9U || *p == '.') {
		zlong v;
		double dv;
		int rs = 0;
		if (*p != '.' && mbc_lex_decimal(&p, &v)) {
		    ctx->tok_val = v;
		    ctx->tok_is_float = 0;
		    tok = NUM;
		} else if (mbc_lex_float(&p, &dv, &rs)) {
		    ctx->tok_fval = dv;
		    ctx->tok_is_float = 1;
		    ctx->vw->h->flags |= MBC_F_MIXED;
		    if (rs)
			ctx->vw->h->flags |= MBC_F_FROUND_NEAREST;
		    tok = NUM;
		} else {
		    ctx->failed = 1;
		    ctx->tok = MBC_TOK_BAD;
		    return;
		}
	    } else if ((unsigned char)*p <= 0x7f &&
		       (typtab[(unsigned char)*p] & IIDENT)) {
		const char *start = p;
		size_t len;
		while ((unsigned char)*p <= 0x7f &&
		       (typtab[(unsigned char)*p] & IIDENT))
		    p++;
		if ((unsigned char)*p > 0x7f) {
		    ctx->failed = 1;
		    ctx->tok = MBC_TOK_BAD;
		    return;
		}
		len = (size_t)(p - start);
		if (*p == '[' || *p == '(') {
		    char delim = *p++;
		    ctx->tok_var = mbc_add_var(ctx, start, len);
		    if (ctx->tok_var < 0) {
			ctx->tok = MBC_TOK_BAD;
			return;
		    }
		    tok = (delim == '[') ? MBC_TOK_ARR : MBC_TOK_CALL;
		    break;
		}
		if (len == 3 &&
		    ((((start[0] | 32) == 'n') && ((start[1] | 32) == 'a') &&
		      ((start[2] | 32) == 'n')) ||
		     (((start[0] | 32) == 'i') && ((start[1] | 32) == 'n') &&
		      ((start[2] | 32) == 'f')))) {
		    ctx->failed = 1;
		    ctx->tok = MBC_TOK_BAD;
		    return;
		}
		ctx->tok_var = mbc_add_var(ctx, start, len);
		if (ctx->tok_var < 0) {
		    ctx->tok = MBC_TOK_BAD;
		    return;
		}
		tok = ID;
	    } else {
		tok = MBC_TOK_BAD;
	    }
	    break;
	}
	break;
    }
    ctx->p = p;
    if (tok == MBC_TOK_BAD) {
	ctx->failed = 1;
	ctx->tok = MBC_TOK_BAD;
	return;
    }
    if (tok == MBC_TOK_ARR || tok == MBC_TOK_CALL) {
	if (!ctx->unary) {
	    ctx->failed = 1;
	    ctx->tok = MBC_TOK_BAD;
	    return;
	}
	ctx->unary = 1;
	ctx->tok = tok;
	return;
    }
    if (tok == MBC_TOK_RBRACK) {
	if (ctx->unary) {
	    ctx->failed = 1;
	    ctx->tok = MBC_TOK_BAD;
	    return;
	}
	ctx->unary = 0;
	ctx->tok = tok;
	return;
    }
    {
	int tp = type[tok];
	if (tp & (OP_A2|OP_A2IR|OP_A2IO|OP_E2|OP_E2IO|OP_OP)) {
	    if (ctx->unary) {
		ctx->failed = 1;
		ctx->tok = MBC_TOK_BAD;
		return;
	    }
	} else {
	    if (!ctx->unary) {
		ctx->failed = 1;
		ctx->tok = MBC_TOK_BAD;
		return;
	    }
	}
	ctx->unary = !(tp & OP_OPF);
    }
    ctx->tok = tok;
}

static void
mbc_record_write(struct mbc_compile_ctx *ctx, int vid, int op_pos)
{
    ctx->write_count++;
    ctx->last_write_op = (short)op_pos;
    ctx->vw->h->write_mask |= (unsigned short)(1U << vid);
}

static int
mbc_parse_expr(struct mbc_compile_ctx *ctx, int pc, int depth)
{
    const int *ptab = ctx->ptab;
    struct mbc_view *vw = ctx->vw;
    struct mbc_hdr *bc = vw->h;

    if (ctx->failed || depth > 24) {
	ctx->failed = 1;
	return 0;
    }

    switch (ctx->tok) {
    case NUM: {
	if (ctx->tok_is_float) {
	    int ci = mbc_add_fconst(ctx, ctx->tok_fval);
	    if (ci < 0 || mbc_emit(ctx, MBC_PUSH_FCONST, (unsigned)ci) < 0)
		return 0;
	} else {
	    int ci = mbc_add_const(ctx, ctx->tok_val);
	    if (ci < 0 || mbc_emit(ctx, MBC_PUSH_CONST, (unsigned)ci) < 0)
		return 0;
	}
	mbc_next(ctx);
	break;
    }
    case ID: {
	int vid = ctx->tok_var;
	if ((bc->arr_mask | bc->func_mask) & (1U << vid)) {
	    ctx->failed = 1;
	    return 0;
	}
	ctx->scalar_mask |= (unsigned short)(1U << vid);
	mbc_next(ctx);
	if (ctx->failed)
	    return 0;
	if ((ctx->tok == POSTPLUS || ctx->tok == POSTMINUS) &&
	    ptab[ctx->tok] <= pc) {
	    int pos = mbc_emit(ctx, ctx->tok == POSTPLUS ? MBC_POSTINC : MBC_POSTDEC,
			       (unsigned)vid);
	    if (pos < 0)
		return 0;
	    mbc_record_write(ctx, vid, pos);
	    mbc_next(ctx);
	} else if (ctx->tok >= EQ && ctx->tok <= SHRIGHTEQ &&
		   ptab[ctx->tok] <= pc) {
	    int atop = ctx->tok;
	    unsigned op_code;
	    int pos;
	    mbc_next(ctx);
	    if (!mbc_parse_expr(ctx, ptab[atop], depth + 1))
		return 0;
	    switch (atop) {
	    case EQ:        op_code = MBC_STORE_VAR; break;
	    case PLUSEQ:    op_code = MBC_C_ADD; break;
	    case MINUSEQ:   op_code = MBC_C_SUB; break;
	    case MULEQ:     op_code = MBC_C_MUL; break;
	    case DIVEQ:     op_code = MBC_C_DIV; bc->flags |= MBC_F_HAS_DIV; break;
	    case MODEQ:     op_code = MBC_C_MOD; bc->flags |= MBC_F_HAS_DIV; break;
	    case ANDEQ:     op_code = MBC_C_AND; bc->flags |= MBC_F_HAS_BITOP; break;
	    case XOREQ:     op_code = MBC_C_XOR; bc->flags |= MBC_F_HAS_BITOP; break;
	    case OREQ:      op_code = MBC_C_OR;  bc->flags |= MBC_F_HAS_BITOP; break;
	    case SHLEFTEQ:  op_code = MBC_C_SHL; bc->flags |= MBC_F_HAS_BITOP; break;
	    case SHRIGHTEQ: op_code = MBC_C_SHR; bc->flags |= MBC_F_HAS_BITOP; break;
	    default:        ctx->failed = 1; return 0;
	    }
	    pos = mbc_emit(ctx, op_code, (unsigned)vid);
	    if (pos < 0)
		return 0;
	    mbc_record_write(ctx, vid, pos);
	} else {
	    if (mbc_emit(ctx, MBC_LOAD_VAR, (unsigned)vid) < 0)
		return 0;
	}
	break;
    }
    case MBC_TOK_ARR: {
	int vid = ctx->tok_var;
	if ((ctx->scalar_mask | bc->func_mask) & (1U << vid)) {
	    ctx->failed = 1;
	    return 0;
	}
	bc->arr_mask |= (unsigned short)(1U << vid);
	bc->flags |= MBC_F_HAS_ARR;
	mbc_next(ctx);
	if (!mbc_parse_expr(ctx, ptab[COMMA] - 1, depth + 1))
	    return 0;
	if (ctx->tok != MBC_TOK_RBRACK) {
	    ctx->failed = 1;
	    return 0;
	}
	mbc_next(ctx);
	if (ctx->failed)
	    return 0;
	if (ctx->tok == POSTPLUS || ctx->tok == POSTMINUS) {
	    unsigned op_code = (ctx->tok == POSTPLUS) ?
		MBC_POSTINC_ARR : MBC_POSTDEC_ARR;
	    int pos;
	    mbc_next(ctx);
	    bc->flags |= MBC_F_MIXED;
	    pos = mbc_emit(ctx, op_code, (unsigned)vid);
	    if (pos < 0)
		return 0;
	    mbc_record_write(ctx, vid, pos);
	} else if (ctx->tok == EQ || ctx->tok == PLUSEQ ||
		   ctx->tok == MINUSEQ || ctx->tok == MULEQ ||
		   ctx->tok == DIVEQ || ctx->tok == MODEQ) {
	    int otok = ctx->tok;
	    unsigned op_code;
	    int pos;
	    mbc_next(ctx);
	    if (!mbc_parse_expr(ctx, ptab[otok], depth + 1))
		return 0;
	    switch (otok) {
	    case EQ:      op_code = MBC_STORE_ARR; break;
	    case PLUSEQ:  op_code = MBC_C_ADD_ARR; break;
	    case MINUSEQ: op_code = MBC_C_SUB_ARR; break;
	    case MULEQ:   op_code = MBC_C_MUL_ARR; break;
	    case DIVEQ:   op_code = MBC_C_DIV_ARR; bc->flags |= MBC_F_HAS_DIV; break;
	    case MODEQ:   op_code = MBC_C_MOD_ARR; bc->flags |= MBC_F_HAS_DIV; break;
	    default:      ctx->failed = 1; return 0;
	    }
	    bc->flags |= MBC_F_MIXED;
	    pos = mbc_emit(ctx, op_code, (unsigned)vid);
	    if (pos < 0)
		return 0;
	    mbc_record_write(ctx, vid, pos);
	} else if (ctx->tok >= EQ && ctx->tok <= SHRIGHTEQ) {
	    ctx->failed = 1;
	    return 0;
	} else {
	    if (mbc_emit(ctx, MBC_LOAD_ARR, (unsigned)vid) < 0)
		return 0;
	}
	break;
    }
    case MBC_TOK_CALL: {
	int fid = ctx->tok_var;
	unsigned argc = 0;
	if ((ctx->scalar_mask | bc->arr_mask) & (1U << fid)) {
	    ctx->failed = 1;
	    return 0;
	}
	bc->func_mask |= (unsigned short)(1U << fid);
	bc->flags |= MBC_F_MIXED | MBC_F_HAS_FUNC;
	mbc_next(ctx);
	if (ctx->failed || ctx->tok == M_OUTPAR) {
	    ctx->failed = 1;
	    return 0;
	}
	for (;;) {
	    if (argc >= 3) {
		ctx->failed = 1;
		return 0;
	    }
	    if (!mbc_parse_expr(ctx, ptab[COMMA] - 1, depth + 1))
		return 0;
	    argc++;
	    if (ctx->tok == COMMA) {
		mbc_next(ctx);
		continue;
	    }
	    if (ctx->tok == M_OUTPAR) {
		mbc_next(ctx);
		break;
	    }
	    ctx->failed = 1;
	    return 0;
	}
	if (mbc_emit(ctx, MBC_CALL_FUNC, ((unsigned)fid << 2) | argc) < 0)
	    return 0;
	break;
    }
    case M_INPAR:
	mbc_next(ctx);
	if (!mbc_parse_expr(ctx, ptab[COMMA] + 1, depth + 1))
	    return 0;
	if (ctx->tok != M_OUTPAR) {
	    ctx->failed = 1;
	    return 0;
	}
	mbc_next(ctx);
	break;
    case UPLUS:
	mbc_next(ctx);
	if (!mbc_parse_expr(ctx, ptab[UPLUS], depth + 1))
	    return 0;
	break;
    case UMINUS:
	mbc_next(ctx);
	if (!mbc_parse_expr(ctx, ptab[UMINUS], depth + 1))
	    return 0;
	if (mbc_emit(ctx, MBC_NEG, 0) < 0)
	    return 0;
	break;
    case NOT:
	mbc_next(ctx);
	if (!mbc_parse_expr(ctx, ptab[NOT], depth + 1))
	    return 0;
	if (mbc_emit(ctx, MBC_NOT, 0) < 0)
	    return 0;
	break;
    case COMP:
	mbc_next(ctx);
	if (!mbc_parse_expr(ctx, ptab[COMP], depth + 1))
	    return 0;
	bc->flags |= MBC_F_HAS_BITOP;
	if (mbc_emit(ctx, MBC_COMP, 0) < 0)
	    return 0;
	break;
    case PREPLUS:
    case PREMINUS: {
	int is_inc = (ctx->tok == PREPLUS);
	int vid, pos;
	mbc_next(ctx);
	if (ctx->failed) {
	    ctx->failed = 1;
	    return 0;
	}
	if (ctx->tok == MBC_TOK_ARR) {
	    vid = ctx->tok_var;
	    if ((ctx->scalar_mask | bc->func_mask) & (1U << vid)) {
		ctx->failed = 1;
		return 0;
	    }
	    bc->arr_mask |= (unsigned short)(1U << vid);
	    bc->flags |= MBC_F_HAS_ARR | MBC_F_MIXED;
	    mbc_next(ctx);
	    if (!mbc_parse_expr(ctx, ptab[COMMA] - 1, depth + 1))
		return 0;
	    if (ctx->tok != MBC_TOK_RBRACK) {
		ctx->failed = 1;
		return 0;
	    }
	    mbc_next(ctx);
	    if (ctx->failed || ctx->tok == POSTPLUS || ctx->tok == POSTMINUS ||
		(ctx->tok >= EQ && ctx->tok <= SHRIGHTEQ)) {
		ctx->failed = 1;
		return 0;
	    }
	    pos = mbc_emit(ctx, is_inc ? MBC_PREINC_ARR : MBC_PREDEC_ARR,
			   (unsigned)vid);
	    if (pos < 0)
		return 0;
	    mbc_record_write(ctx, vid, pos);
	    break;
	}
	if (ctx->tok != ID) {
	    ctx->failed = 1;
	    return 0;
	}
	vid = ctx->tok_var;
	if ((bc->arr_mask | bc->func_mask) & (1U << vid)) {
	    ctx->failed = 1;
	    return 0;
	}
	ctx->scalar_mask |= (unsigned short)(1U << vid);
	mbc_next(ctx);
	if (ctx->failed || ctx->tok == POSTPLUS || ctx->tok == POSTMINUS) {
	    ctx->failed = 1;
	    return 0;
	}
	pos = mbc_emit(ctx, is_inc ? MBC_PREINC : MBC_PREDEC, (unsigned)vid);
	if (pos < 0)
	    return 0;
	mbc_record_write(ctx, vid, pos);
	break;
    }
    default:
	ctx->failed = 1;
	return 0;
    }

    while (!ctx->failed && ctx->tok != MBC_TOK_BAD &&
	   ctx->tok < MBC_TOK_ARR && ptab[ctx->tok] <= pc) {
	int otok = ctx->tok;
	switch (otok) {
	case QUEST: {
	    int j_else, j_end;
	    mbc_next(ctx);
	    bc->flags |= MBC_F_HAS_BRANCH;
	    j_else = mbc_emit(ctx, MBC_JZ_POP, 0);
	    if (j_else < 0)
		return 0;
	    if (!mbc_parse_expr(ctx, ptab[COLON] - 1, depth + 1))
		return 0;
	    if (ctx->tok != COLON) {
		ctx->failed = 1;
		return 0;
	    }
	    mbc_next(ctx);
	    j_end = mbc_emit(ctx, MBC_JMP, 0);
	    if (j_end < 0)
		return 0;
	    vw->ops[j_else] = MBC_OP(MBC_JZ_POP, bc->nops);
	    if (!mbc_parse_expr(ctx, ptab[QUEST], depth + 1))
		return 0;
	    vw->ops[j_end] = MBC_OP(MBC_JMP, bc->nops);
	    break;
	}
	case DAND: {
	    int j_done;
	    mbc_next(ctx);
	    bc->flags |= MBC_F_HAS_BRANCH;
	    j_done = mbc_emit(ctx, MBC_JZ_KEEP, 0);
	    if (j_done < 0)
		return 0;
	    if (!mbc_parse_expr(ctx, ptab[DAND] - 1, depth + 1))
		return 0;
	    if (mbc_emit(ctx, MBC_TOBOOL, 0) < 0)
		return 0;
	    vw->ops[j_done] = MBC_OP(MBC_JZ_KEEP, bc->nops);
	    break;
	}
	case DOR: {
	    int j_done;
	    mbc_next(ctx);
	    bc->flags |= MBC_F_HAS_BRANCH;
	    j_done = mbc_emit(ctx, MBC_JNZ_ONE, 0);
	    if (j_done < 0)
		return 0;
	    if (!mbc_parse_expr(ctx, ptab[DOR] - 1, depth + 1))
		return 0;
	    if (mbc_emit(ctx, MBC_TOBOOL, 0) < 0)
		return 0;
	    vw->ops[j_done] = MBC_OP(MBC_JNZ_ONE, bc->nops);
	    break;
	}
	case COMMA:
	    mbc_next(ctx);
	    bc->flags |= MBC_F_HAS_COMMA;
	    if (mbc_emit(ctx, MBC_POP, 0) < 0)
		return 0;
	    if (!mbc_parse_expr(ctx, ptab[COMMA], depth + 1))
		return 0;
	    break;
	case MUL:
	case DIV:
	case MOD:
	case PLUS:
	case MINUS:
	case SHLEFT:
	case SHRIGHT:
	case LES:
	case LEQ:
	case GRE:
	case GEQ:
	case DEQ:
	case NEQ:
	case AND:
	case XOR:
	case OR:
	case DXOR:
	case POWER: {
	    unsigned op_code;
	    int rhs_pc = ptab[otok] - (MTYPE(type[otok]) != RL);
	    mbc_next(ctx);
	    if (!mbc_parse_expr(ctx, rhs_pc, depth + 1))
		return 0;
	    switch (otok) {
	    case MUL:     op_code = MBC_MUL; break;
	    case DIV:     op_code = MBC_DIV; bc->flags |= MBC_F_HAS_DIV; break;
	    case MOD:     op_code = MBC_MOD; bc->flags |= MBC_F_HAS_DIV; break;
	    case PLUS:    op_code = MBC_ADD; break;
	    case MINUS:   op_code = MBC_SUB; break;
	    case SHLEFT:  op_code = MBC_SHL; bc->flags |= MBC_F_HAS_BITOP; break;
	    case SHRIGHT: op_code = MBC_SHR; bc->flags |= MBC_F_HAS_BITOP; break;
	    case LES:     op_code = MBC_LES; break;
	    case LEQ:     op_code = MBC_LEQ; break;
	    case GRE:     op_code = MBC_GRE; break;
	    case GEQ:     op_code = MBC_GEQ; break;
	    case DEQ:     op_code = MBC_DEQ; break;
	    case NEQ:     op_code = MBC_NEQ; break;
	    case AND:     op_code = MBC_AND; bc->flags |= MBC_F_HAS_BITOP; break;
	    case XOR:     op_code = MBC_XOR; bc->flags |= MBC_F_HAS_BITOP; break;
	    case OR:      op_code = MBC_OR;  bc->flags |= MBC_F_HAS_BITOP; break;
	    case DXOR:    op_code = MBC_DXOR; bc->flags |= MBC_F_HAS_BITOP; break;
	    case POWER:   op_code = MBC_POWER; bc->flags |= MBC_F_HAS_DIV; break;
	    default:      ctx->failed = 1; return 0;
	    }
	    if (mbc_emit(ctx, op_code, 0) < 0)
		return 0;
	    break;
	}
	default:
	    ctx->failed = 1;
	    return 0;
	}
    }
    return !ctx->failed;
}

static int PSH_COLD_NOINLINE
mbc_compile(struct mbc_view *vw, const char *s, unsigned len,
	    unsigned hash, int cprec)
{
    struct mbc_compile_ctx ctx;
    struct mbc_hdr *bc = vw->h;

    bc->hash = hash;
    bc->const_fmask = 0;
    bc->src_len = (unsigned short)len;
    bc->write_mask = 0;
    bc->arr_mask = 0;
    bc->func_mask = 0;
    bc->cprec = (unsigned char)cprec;
    bc->valid = 2;
    bc->nvars = 0;
    bc->nconsts = 0;
    bc->nops = 0;
    bc->flags = 0;
    bc->param_gen = 0;
    bc->param_mode = 0;
    bc->epoch = ++mbc_slot_epoch_counter;
    memcpy(vw->src, s, len);

    ctx.vw = vw;
    ctx.ptab = cprec ? c_prec : z_prec;
    ctx.p = s;
    ctx.tok = MBC_TOK_BAD;
    ctx.unary = 1;
    ctx.tok_var = -1;
    ctx.tok_is_float = 0;
    ctx.tok_val = 0;
    ctx.tok_fval = 0.0;
    ctx.var_used = 0;
    ctx.write_count = 0;
    ctx.scalar_mask = 0;
    ctx.last_write_op = -1;
    ctx.failed = 0;

    mbc_next(&ctx);
    if (ctx.failed || ctx.tok == EOI)
	return 0;
    if (!mbc_parse_expr(&ctx, ctx.ptab[COMMA] + 1, 0) ||
	ctx.failed || ctx.tok != EOI || bc->nops == 0)
	return 0;

    if (ctx.write_count > 0) {
	bc->flags |= MBC_F_HAS_WRITE;
	if (ctx.write_count == 1 && ctx.last_write_op == (short)(bc->nops - 1))
	    bc->flags |= MBC_F_SAFE_SINGLE_END;
    }

    vw->ops[bc->nops] = MBC_HALT;
    bc->valid = 1;
    return 1;
}

static inline Param
mbc_lookup_param(const char *name, unsigned hashval)
{
    unsigned hsize = (unsigned)paramtab->hsize;
    unsigned bucket = ((hsize & (hsize - 1)) == 0) ? (hashval & (hsize - 1))
						   : (hashval % hsize);
    unsigned char c0 = (unsigned char)name[0];
    HashNode hp;

    for (hp = paramtab->nodes[bucket]; hp; hp = hp->next) {
	if ((unsigned char)hp->nam[0] == c0 &&
	    strcmp(hp->nam + 1, name + 1) == 0)
	    return (Param)hp;
    }
    return NULL;
}

static inline int
mbc_is_writable_int(Param pm)
{
    return pm != NULL && !pm->env &&
	!(pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_READONLY|
			    PM_RESTRICTED|PM_EXPORTED|PM_DEFAULTED)) &&
	PM_TYPE(pm->node.flags) == PM_INTEGER &&
	pm->gsu.i == &stdinteger_gsu &&
	(!isset(WARNNESTEDVAR) || pm->level >= locallevel);
}

static int PSH_COLD_NOINLINE
mbc_read_var(const struct mbc_view *vw, Param *pms, unsigned vi, zlong *out)
{
    Param pm = pms[vi];
    if (pm) {
	*out = pm->u.val;
	return 1;
    }
    pm = mbc_lookup_param(vw->var_buf + vw->var_off[vi], vw->var_hash[vi]);
    if (!pm) {
	if (isset(UNSET)) {
	    *out = 0;
	    return 1;
	}
	return 0;
    }
    if (pm->node.flags & PM_AUTOLOAD)
	return 0;
    if (pm->node.flags & PM_UNSET) {
	if (isset(UNSET)) {
	    *out = 0;
	    return 1;
	}
	return 0;
    }
    {
	int pmt = PM_TYPE(pm->node.flags);
	if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu) {
	    pms[vi] = pm;
	    *out = pm->u.val;
	    return 1;
	}
	if (pmt == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
	    const char *sv = pm->u.str;
	    if (!sv || !*sv) {
		*out = 0;
		return 1;
	    }
	    return math_parse_plain_decimal(sv, out);
	}
    }
    return 0;
}

static Param PSH_COLD_NOINLINE
mbc_get_writable_int(const struct mbc_view *vw, Param *pms, unsigned vi)
{
    Param pm = pms[vi];
    if (!pm)
	pm = mbc_lookup_param(vw->var_buf + vw->var_off[vi], vw->var_hash[vi]);
    if (!mbc_is_writable_int(pm))
	return NULL;
    pms[vi] = pm;
    return pm;
}

static inline void
mbc_view_small(struct mbc_view *vw, unsigned slot)
{
    struct math_bc_small *sm = &mbc_small[slot];
    vw->h = &sm->h;
    vw->src = sm->src;
    vw->var_buf = sm->var_buf;
    vw->var_off = sm->var_off;
    vw->var_hash = sm->var_hash;
    vw->pms = sm->pms;
    vw->consts = sm->consts;
    vw->ops = sm->ops;
    vw->max_vars = MBC_SMALL_VARS;
    vw->max_varbuf = MBC_SMALL_VARBUF;
    vw->max_consts = MBC_SMALL_CONSTS;
    vw->max_ops = MBC_SMALL_OPS;
}

static inline void
mbc_view_large(struct mbc_view *vw, unsigned slot)
{
    struct math_bc_large *lg = &mbc_large[slot];
    vw->h = &lg->h;
    vw->src = lg->src;
    vw->var_buf = lg->var_buf;
    vw->var_off = lg->var_off;
    vw->var_hash = lg->var_hash;
    vw->pms = lg->pms;
    vw->consts = lg->consts;
    vw->ops = lg->ops;
    vw->max_vars = MBC_LARGE_VARS;
    vw->max_varbuf = MBC_LARGE_VARBUF;
    vw->max_consts = MBC_LARGE_CONSTS;
    vw->max_ops = MBC_LARGE_OPS;
}

static int mbc_exec_vm_mixed(const struct mbc_view *vw,
			     struct mbc_site_entry *se, mnumber *out);

static inline int
mbc_is_writable_num(Param pm)
{
    int pmt;
    if (!pm || pm->env ||
	(pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_READONLY|
			   PM_RESTRICTED|PM_EXPORTED|PM_DEFAULTED)) ||
	(isset(WARNNESTEDVAR) && pm->level < locallevel))
	return 0;
    pmt = PM_TYPE(pm->node.flags);
    if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu)
	return 1;
    if ((pmt == PM_FFLOAT || pmt == PM_EFLOAT) && pm->gsu.f == &stdfloat_gsu)
	return 2;
    return 0;
}

static inline int
mbc_read_var_num(const struct mbc_view *vw, Param *pms, unsigned vi,
		 mnumber *out)
{
    Param pm = pms[vi];
    int pmt;

    if (pm) {
	pmt = PM_TYPE(pm->node.flags);
	if (pmt == PM_INTEGER) {
	    out->type = MN_INTEGER;
	    out->u.l = pm->u.val;
	} else {
	    out->type = MN_FLOAT;
	    out->u.d = pm->u.dval;
	}
	return 1;
    }
    pm = mbc_lookup_param(vw->var_buf + vw->var_off[vi], vw->var_hash[vi]);
    if (!pm) {
	if (isset(UNSET)) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return 1;
	}
	return 0;
    }
    if (pm->node.flags & PM_AUTOLOAD)
	return 0;
    if (pm->node.flags & PM_UNSET) {
	if (isset(UNSET)) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return 1;
	}
	return 0;
    }
    pmt = PM_TYPE(pm->node.flags);
    if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu) {
	pms[vi] = pm;
	out->type = MN_INTEGER;
	out->u.l = pm->u.val;
	return 1;
    }
    if ((pmt == PM_FFLOAT || pmt == PM_EFLOAT) && pm->gsu.f == &stdfloat_gsu) {
	pms[vi] = pm;
	out->type = MN_FLOAT;
	out->u.d = pm->u.dval;
	return 1;
    }
    if (pmt == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
	const char *sv = pm->u.str;
	zlong iv;
	double dv;
	if (!sv || !*sv) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return 1;
	}
	if (math_parse_plain_decimal(sv, &iv)) {
	    out->type = MN_INTEGER;
	    out->u.l = iv;
	    return 1;
	}
	{
	    int neg = 0;
	    const char *sp = sv;
	    while (*sp == ' ' || *sp == '\t')
		sp++;
	    if (*sp == '-') {
		if (psh_fegetround() != FE_TONEAREST)
		    return 0;
		neg = 1;
		sp++;
	    } else if (*sp == '+') {
		sp++;
	    }
	    if (math_lex_plain_float(&sp, &dv) && !*sp) {
		out->type = MN_FLOAT;
		out->u.d = neg ? -dv : dv;
		return 1;
	    }
	}
    }
    return 0;
}

static Param PSH_COLD_NOINLINE
mbc_get_writable_num(const struct mbc_view *vw, Param *pms, unsigned vi,
		     int *kind_out)
{
    Param pm = pms[vi];
    int kind;
    if (!pm)
	pm = mbc_lookup_param(vw->var_buf + vw->var_off[vi], vw->var_hash[vi]);
    kind = mbc_is_writable_num(pm);
    if (!kind)
	return NULL;
    pms[vi] = pm;
    *kind_out = kind;
    return pm;
}

static inline int
mbc_to_zlong_safe(mnumber v, zlong *out)
{
    if (v.type == MN_INTEGER) {
	*out = v.u.l;
	return 1;
    }
    if (v.u.d >= -9007199254740992.0 && v.u.d <= 9007199254740992.0) {
	*out = (zlong)v.u.d;
	return 1;
    }
    return 0;
}

static inline int
mbc_bop_truthy(mnumber v, int *truth_out)
{
    if (v.type == MN_INTEGER) {
	*truth_out = (v.u.l != 0);
	return 1;
    }
    /* Match bop()'s int truncation of (zlong)d; bail outside 32-bit range or NaN. */
    if (v.u.d > -2147483648.0 && v.u.d < 2147483648.0) {
	*truth_out = ((zlong)v.u.d != 0);
	return 1;
    }
    return 0;
}

static Param PSH_COLD_NOINLINE
mbc_get_readable_arr(const struct mbc_view *vw, Param *pms, unsigned vi)
{
    Param pm = pms[vi];
    if (!pm) {
	if (isset(KSHARRAYS))
	    return NULL;
	pm = mbc_lookup_param(vw->var_buf + vw->var_off[vi], vw->var_hash[vi]);
	if (!pm || PM_TYPE(pm->node.flags) != PM_ARRAY ||
	    pm->gsu.a != &stdarray_gsu ||
	    (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|PM_TIED)))
	    return NULL;
	pms[vi] = pm;
    }
    return pm;
}

static inline int
mbc_is_writable_arr(Param pm)
{
    if (!pm || PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu || pm->env || pm->ename ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_READONLY |
			   PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNIQUE | PM_ARRAY_EXPOSED)))
	return 0;
    if (isset(WARNNESTEDVAR) && pm->level < locallevel)
	return 0;
    return 1;
}

static Param PSH_COLD_NOINLINE
mbc_get_writable_arr(const struct mbc_view *vw, Param *pms, unsigned vi)
{
    Param pm = pms[vi];
    if (!pm) {
	if (isset(KSHARRAYS))
	    return NULL;
	pm = mbc_lookup_param(vw->var_buf + vw->var_off[vi], vw->var_hash[vi]);
	if (!mbc_is_writable_arr(pm))
	    return NULL;
	pms[vi] = pm;
    } else if (!mbc_is_writable_arr(pm)) {
	return NULL;
    }
    return pm;
}

static inline int
mbc_parse_elem_num(const char *sv, mnumber *out)
{
    zlong iv;
    double dv;
    int neg = 0;
    const char *sp;

    if (!sv || !*sv) {
	out->type = MN_INTEGER;
	out->u.l = 0;
	return 1;
    }
    if (math_parse_plain_decimal(sv, &iv)) {
	out->type = MN_INTEGER;
	out->u.l = iv;
	return 1;
    }
    sp = sv;
    while (*sp == ' ' || *sp == '\t')
	sp++;
    if (*sp == '-') {
	if (psh_fegetround() != FE_TONEAREST)
	    return 0;
	neg = 1;
	sp++;
    } else if (*sp == '+') {
	sp++;
    }
    if (math_lex_plain_float(&sp, &dv) && !*sp) {
	out->type = MN_FLOAT;
	out->u.d = neg ? -dv : dv;
	return 1;
    }
    return 0;
}

/**/
int
psh_parse_math_elem_num(const char *sv, mnumber *out)
{
    return mbc_parse_elem_num(sv, out);
}

struct mbc_arr_undo {
    Param pm;
    zlong idx;
    size_t orig_len;
    unsigned char prev_tag;
    mnumber prev_val;
};

static int
mbc_exec_vm_mixed(const struct mbc_view *vw, struct mbc_site_entry *se,
		  mnumber *out)
{
    struct mbc_hdr *bc = vw->h;
    Param pms_buf[MBC_MAX_VARS];
    int pms_cached = (bc->param_gen == psh_param_struct_gen &&
		      bc->param_level == locallevel &&
		      bc->param_mode == 2 &&
		      !isset(WARNNESTEDVAR) && !isset(KSHARRAYS));
    Param *pms = pms_cached ? vw->pms : pms_buf;
    mnumber orig_nums[MBC_MAX_VARS];
    struct mbc_arr_undo arr_undo[8];
    int arr_undo_n = 0;
    mnumber stk[MBC_STACK_SZ];
    int top = -1;
    unsigned pc = 0, nops, vi;
    int demote = 0, saved_orig = 0;

    if (bc->const_fmask) {
#ifdef PSH_MATH_LOCALE_OBJECT
	if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE)
	    return 0;
#endif
	if ((bc->flags & MBC_F_FROUND_NEAREST) &&
	    psh_fegetround() != FE_TONEAREST)
	    return 0;
    }

    if (!pms_cached) {
	for (vi = 0; vi < bc->nvars; vi++)
	    pms[vi] = NULL;
    }

    queue_signals();

    if ((bc->flags & MBC_F_HAS_WRITE) && !(bc->flags & MBC_F_SAFE_SINGLE_END)) {
	if (pms_cached) {
	    for (vi = 0; vi < bc->nvars; vi++) {
		if ((bc->write_mask & (1U << vi)) &&
		    !(bc->arr_mask & (1U << vi))) {
		    if (PM_TYPE(pms[vi]->node.flags) == PM_INTEGER) {
			orig_nums[vi].type = MN_INTEGER;
			orig_nums[vi].u.l = pms[vi]->u.val;
		    } else {
			orig_nums[vi].type = MN_FLOAT;
			orig_nums[vi].u.d = pms[vi]->u.dval;
		    }
		}
	    }
	} else {
	    for (vi = 0; vi < bc->nvars; vi++) {
		if (bc->func_mask & (1U << vi)) {
		    continue;
		} else if (bc->arr_mask & (1U << vi)) {
		    if (bc->write_mask & (1U << vi)) {
			if (!mbc_get_writable_arr(vw, pms, vi))
			    goto fallback;
		    } else {
			if (!mbc_get_readable_arr(vw, pms, vi))
			    goto fallback;
		    }
		} else if (bc->write_mask & (1U << vi)) {
		    int kind;
		    if (!mbc_get_writable_num(vw, pms, vi, &kind)) {
			demote = 1;
			goto fallback;
		    }
		    if (kind == 1) {
			orig_nums[vi].type = MN_INTEGER;
			orig_nums[vi].u.l = pms[vi]->u.val;
		    } else {
			orig_nums[vi].type = MN_FLOAT;
			orig_nums[vi].u.d = pms[vi]->u.dval;
		    }
		} else {
		    mnumber dummy;
		    if (!mbc_read_var_num(vw, pms, vi, &dummy)) {
			demote = 1;
			goto fallback;
		    }
		}
	    }
	}
	saved_orig = 1;
    }

    nops = bc->nops;
    while (pc < nops) {
	unsigned short ins = vw->ops[pc++];
	unsigned op_code = ins >> 8;
	unsigned arg = ins & 0xffU;

	switch (op_code) {
	case MBC_PUSH_CONST:
	    stk[++top].type = MN_INTEGER;
	    stk[top].u.l = vw->consts[arg].l;
	    break;
	case MBC_PUSH_FCONST:
	    stk[++top].type = MN_FLOAT;
	    stk[top].u.d = vw->consts[arg].d;
	    break;
	case MBC_LOAD_VAR: {
	    Param pm = pms[arg];
	    if (pm) {
		if (PM_TYPE(pm->node.flags) == PM_INTEGER) {
		    stk[++top].type = MN_INTEGER;
		    stk[top].u.l = pm->u.val;
		} else {
		    stk[++top].type = MN_FLOAT;
		    stk[top].u.d = pm->u.dval;
		}
	    } else {
		mnumber v;
		if (!mbc_read_var_num(vw, pms, arg, &v)) {
		    demote = 1;
		    goto fallback;
		}
		stk[++top] = v;
	    }
	    break;
	}
	case MBC_STORE_VAR: {
	    int kind;
	    Param pm = mbc_get_writable_num(vw, pms, arg, &kind);
	    if (!pm) { demote = 1; goto fallback; }
	    if (kind == 1) {
		zlong iv;
		if (!mbc_to_zlong_safe(stk[top], &iv))
		    goto fallback;
		pm->u.val = iv;
		stk[top].type = MN_INTEGER;
		stk[top].u.l = iv;
	    } else {
		double dv = (stk[top].type == MN_FLOAT) ? stk[top].u.d
							: (double)stk[top].u.l;
		pm->u.dval = dv;
		stk[top].type = MN_FLOAT;
		stk[top].u.d = dv;
	    }
	    break;
	}
	case MBC_PREINC:
	case MBC_PREDEC:
	case MBC_POSTINC:
	case MBC_POSTDEC: {
	    int kind;
	    Param pm = mbc_get_writable_num(vw, pms, arg, &kind);
	    if (!pm) { demote = 1; goto fallback; }
	    if (kind == 1) {
		zlong oldv = pm->u.val;
		zlong newv = (op_code == MBC_PREINC || op_code == MBC_POSTINC)
		    ? (zlong)((zulong)oldv + 1U)
		    : (zlong)((zulong)oldv - 1U);
		pm->u.val = newv;
		stk[++top].type = MN_INTEGER;
		stk[top].u.l = (op_code == MBC_PREINC || op_code == MBC_PREDEC) ? newv : oldv;
	    } else {
		double oldv = pm->u.dval;
		double newv = (op_code == MBC_PREINC || op_code == MBC_POSTINC)
		    ? (oldv + 1.0) : (oldv - 1.0);
		pm->u.dval = newv;
		stk[++top].type = MN_FLOAT;
		stk[top].u.d = (op_code == MBC_PREINC || op_code == MBC_PREDEC) ? newv : oldv;
	    }
	    break;
	}
	case MBC_C_ADD:
	case MBC_C_SUB:
	case MBC_C_MUL:
	case MBC_C_DIV:
	case MBC_C_MOD: {
	    int kind;
	    Param pm = mbc_get_writable_num(vw, pms, arg, &kind);
	    mnumber a, b = stk[top], res;
	    if (!pm) { demote = 1; goto fallback; }
	    if (kind == 1) { a.type = MN_INTEGER; a.u.l = pm->u.val; }
	    else           { a.type = MN_FLOAT;   a.u.d = pm->u.dval; }
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		res.type = MN_INTEGER;
		if (op_code == MBC_C_ADD)
		    res.u.l = (zlong)((zulong)a.u.l + (zulong)b.u.l);
		else if (op_code == MBC_C_SUB)
		    res.u.l = (zlong)((zulong)a.u.l - (zulong)b.u.l);
		else if (op_code == MBC_C_MUL)
		    res.u.l = (zlong)((zulong)a.u.l * (zulong)b.u.l);
		else if (op_code == MBC_C_DIV) {
		    if (b.u.l == 0) goto fallback;
		    res.u.l = (b.u.l == -1) ? (zlong)(-(zulong)a.u.l) : (a.u.l / b.u.l);
		} else {
		    if (b.u.l == 0) goto fallback;
		    res.u.l = (b.u.l == -1) ? 0 : (a.u.l % b.u.l);
		}
	    } else {
		double da = (a.type == MN_FLOAT) ? a.u.d : (double)a.u.l;
		double db = (b.type == MN_FLOAT) ? b.u.d : (double)b.u.l;
		res.type = MN_FLOAT;
		if (op_code == MBC_C_ADD)      res.u.d = da + db;
		else if (op_code == MBC_C_SUB) res.u.d = da - db;
		else if (op_code == MBC_C_MUL) res.u.d = da * db;
		else if (op_code == MBC_C_DIV) res.u.d = da / db;
		else                           res.u.d = psh_fmod(da, db);
	    }
	    if (kind == 1) {
		zlong iv;
		if (!mbc_to_zlong_safe(res, &iv))
		    goto fallback;
		pm->u.val = iv;
	    } else {
		pm->u.dval = (res.type == MN_FLOAT) ? res.u.d : (double)res.u.l;
	    }
	    stk[top] = res;
	    break;
	}
	case MBC_C_AND:
	case MBC_C_XOR:
	case MBC_C_OR:
	case MBC_C_SHL:
	case MBC_C_SHR: {
	    int kind;
	    Param pm = mbc_get_writable_num(vw, pms, arg, &kind);
	    mnumber a;
	    zlong ia, ib, res;
	    if (!pm) { demote = 1; goto fallback; }
	    if (kind == 1) { a.type = MN_INTEGER; a.u.l = pm->u.val; }
	    else           { a.type = MN_FLOAT;   a.u.d = pm->u.dval; }
	    if (!mbc_to_zlong_safe(a, &ia) || !mbc_to_zlong_safe(stk[top], &ib))
		goto fallback;
	    if (op_code == MBC_C_AND)      res = ia & ib;
	    else if (op_code == MBC_C_XOR) res = ia ^ ib;
	    else if (op_code == MBC_C_OR)  res = ia | ib;
	    else if (op_code == MBC_C_SHL) res = ia << ib;
	    else                           res = ia >> ib;
	    if (kind == 1) pm->u.val = res;
	    else           pm->u.dval = (double)res;
	    stk[top].type = MN_INTEGER;
	    stk[top].u.l = res;
	    break;
	}
	case MBC_NEG:
	    if (stk[top].type == MN_FLOAT)
		stk[top].u.d = -stk[top].u.d;
	    else
		stk[top].u.l = (zlong)(-(zulong)stk[top].u.l);
	    break;
	case MBC_NOT:
	    if (stk[top].type == MN_FLOAT) {
		stk[top].u.l = !stk[top].u.d;
		stk[top].type = MN_INTEGER;
	    } else {
		stk[top].u.l = !stk[top].u.l;
	    }
	    break;
	case MBC_COMP: {
	    zlong iv;
	    if (!mbc_to_zlong_safe(stk[top], &iv))
		goto fallback;
	    stk[top].type = MN_INTEGER;
	    stk[top].u.l = ~iv;
	    break;
	}
	case MBC_TOBOOL: {
	    int tr;
	    if (!mbc_bop_truthy(stk[top], &tr))
		goto fallback;
	    stk[top].type = MN_INTEGER;
	    stk[top].u.l = (zlong)tr;
	    break;
	}
	case MBC_POP:
	    top--;
	    break;
	case MBC_ADD:
	case MBC_SUB:
	case MBC_MUL:
	case MBC_DIV:
	case MBC_MOD: {
	    mnumber b = stk[top--];
	    mnumber a = stk[top];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		stk[top].type = MN_INTEGER;
		if (op_code == MBC_ADD)
		    stk[top].u.l = (zlong)((zulong)a.u.l + (zulong)b.u.l);
		else if (op_code == MBC_SUB)
		    stk[top].u.l = (zlong)((zulong)a.u.l - (zulong)b.u.l);
		else if (op_code == MBC_MUL)
		    stk[top].u.l = (zlong)((zulong)a.u.l * (zulong)b.u.l);
		else if (op_code == MBC_DIV) {
		    if (b.u.l == 0) goto fallback;
		    stk[top].u.l = (b.u.l == -1) ? (zlong)(-(zulong)a.u.l) : (a.u.l / b.u.l);
		} else {
		    if (b.u.l == 0) goto fallback;
		    stk[top].u.l = (b.u.l == -1) ? 0 : (a.u.l % b.u.l);
		}
	    } else {
		double da = (a.type == MN_FLOAT) ? a.u.d : (double)a.u.l;
		double db = (b.type == MN_FLOAT) ? b.u.d : (double)b.u.l;
		stk[top].type = MN_FLOAT;
		if (op_code == MBC_ADD)      stk[top].u.d = da + db;
		else if (op_code == MBC_SUB) stk[top].u.d = da - db;
		else if (op_code == MBC_MUL) stk[top].u.d = da * db;
		else if (op_code == MBC_DIV) stk[top].u.d = da / db;
		else                         stk[top].u.d = psh_fmod(da, db);
	    }
	    break;
	}
	case MBC_AND:
	case MBC_XOR:
	case MBC_OR:
	case MBC_SHL:
	case MBC_SHR:
	case MBC_DXOR: {
	    zlong ia, ib;
	    if (!mbc_to_zlong_safe(stk[top - 1], &ia) ||
		!mbc_to_zlong_safe(stk[top], &ib))
		goto fallback;
	    top--;
	    stk[top].type = MN_INTEGER;
	    if (op_code == MBC_AND)      stk[top].u.l = ia & ib;
	    else if (op_code == MBC_XOR) stk[top].u.l = ia ^ ib;
	    else if (op_code == MBC_OR)  stk[top].u.l = ia | ib;
	    else if (op_code == MBC_SHL) stk[top].u.l = ia << ib;
	    else if (op_code == MBC_SHR) stk[top].u.l = ia >> ib;
	    else                         stk[top].u.l = (zlong)((ia && !ib) || (!ia && ib));
	    break;
	}
	case MBC_LES:
	case MBC_LEQ:
	case MBC_GRE:
	case MBC_GEQ:
	case MBC_DEQ:
	case MBC_NEQ: {
	    mnumber b = stk[top--];
	    mnumber a = stk[top];
	    zlong r;
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		if (op_code == MBC_LES)      r = (zlong)(a.u.l < b.u.l);
		else if (op_code == MBC_LEQ) r = (zlong)(a.u.l <= b.u.l);
		else if (op_code == MBC_GRE) r = (zlong)(a.u.l > b.u.l);
		else if (op_code == MBC_GEQ) r = (zlong)(a.u.l >= b.u.l);
		else if (op_code == MBC_DEQ) r = (zlong)(a.u.l == b.u.l);
		else                         r = (zlong)(a.u.l != b.u.l);
	    } else {
		double da = (a.type == MN_FLOAT) ? a.u.d : (double)a.u.l;
		double db = (b.type == MN_FLOAT) ? b.u.d : (double)b.u.l;
		if (op_code == MBC_LES)      r = (zlong)(da < db);
		else if (op_code == MBC_LEQ) r = (zlong)(da <= db);
		else if (op_code == MBC_GRE) r = (zlong)(da > db);
		else if (op_code == MBC_GEQ) r = (zlong)(da >= db);
		else if (op_code == MBC_DEQ) r = (zlong)(da == db);
		else                         r = (zlong)(da != db);
	    }
	    stk[top].type = MN_INTEGER;
	    stk[top].u.l = r;
	    break;
	}
	case MBC_POWER: {
	    mnumber b = stk[top--];
	    mnumber a = stk[top];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER &&
		b.u.l >= 0 && b.u.l <= 62) {
		zlong exp = b.u.l;
		zulong res = 1, base = (zulong)a.u.l;
		while (exp > 0) {
		    if (exp & 1)
			res *= base;
		    exp >>= 1;
		    if (exp)
			base *= base;
		}
		stk[top].type = MN_INTEGER;
		stk[top].u.l = (zlong)res;
		break;
	    }
	    {
		double da = (a.type == MN_INTEGER) ? (double)a.u.l : a.u.d;
		double db = (b.type == MN_INTEGER) ? (double)b.u.l : b.u.d;
		if (db <= 0.0 && da == 0.0)
		    goto fallback;
		if (da < 0.0 && (double)(zlong)db != db)
		    goto fallback;
		stk[top].type = MN_FLOAT;
		stk[top].u.d = (db == 2.0) ? (da * da) : psh_pow(da, db);
		break;
	    }
	}
	case MBC_JZ_KEEP: {
	    int tr;
	    if (!mbc_bop_truthy(stk[top], &tr))
		goto fallback;
	    if (!tr) {
		stk[top].type = MN_INTEGER;
		stk[top].u.l = 0;
		pc = arg;
	    } else {
		top--;
	    }
	    break;
	}
	case MBC_JNZ_ONE: {
	    int tr;
	    if (!mbc_bop_truthy(stk[top], &tr))
		goto fallback;
	    if (tr) {
		stk[top].type = MN_INTEGER;
		stk[top].u.l = 1;
		pc = arg;
	    } else {
		top--;
	    }
	    break;
	}
	case MBC_JZ_POP: {
	    mnumber cond = stk[top--];
	    int tr = (cond.type == MN_FLOAT) ? (cond.u.d != 0.0) : (cond.u.l != 0);
	    if (!tr)
		pc = arg;
	    break;
	}
	case MBC_JMP:
	    pc = arg;
	    break;
	case MBC_LOAD_ARR: {
	    Param pm = pms_cached ? pms[arg] : mbc_get_readable_arr(vw, pms, arg);
	    zlong idx;
	    mnumber mv;
	    if (!pm || !mbc_to_zlong_safe(stk[top], &idx) ||
		!psh_num_arr_read(pm, idx, &mv))
		goto fallback;
	    stk[top] = mv;
	    break;
	}
	case MBC_STORE_ARR: {
	    Param pm = pms_cached ? pms[arg] : mbc_get_writable_arr(vw, pms, arg);
	    mnumber val = stk[top--];
	    zlong idx;
	    size_t orig_len = 0;
	    unsigned char prev_tag = 0;
	    mnumber prev_val;
	    if (!pm || !mbc_to_zlong_safe(stk[top], &idx))
		goto fallback;
	    if (!(bc->flags & MBC_F_SAFE_SINGLE_END) && arr_undo_n >= 8)
		goto fallback;
	    if (!psh_num_arr_write(pm, idx, val, &orig_len, &prev_tag, &prev_val))
		goto fallback;
	    if (!(bc->flags & MBC_F_SAFE_SINGLE_END)) {
		arr_undo[arr_undo_n].pm = pm;
		arr_undo[arr_undo_n].idx = idx;
		arr_undo[arr_undo_n].orig_len = orig_len;
		arr_undo[arr_undo_n].prev_tag = prev_tag;
		arr_undo[arr_undo_n].prev_val = prev_val;
		arr_undo_n++;
	    }
	    stk[top] = val;
	    break;
	}
	case MBC_PREINC_ARR:
	case MBC_PREDEC_ARR:
	case MBC_POSTINC_ARR:
	case MBC_POSTDEC_ARR: {
	    Param pm = pms_cached ? pms[arg] : mbc_get_writable_arr(vw, pms, arg);
	    zlong idx;
	    mnumber cur, nv;
	    size_t orig_len = 0;
	    unsigned char prev_tag = 0;
	    mnumber prev_val;
	    int is_inc = (op_code == MBC_PREINC_ARR || op_code == MBC_POSTINC_ARR);
	    if (!pm || !mbc_to_zlong_safe(stk[top], &idx) ||
		!psh_num_arr_read(pm, idx, &cur))
		goto fallback;
	    if (!(bc->flags & MBC_F_SAFE_SINGLE_END) && arr_undo_n >= 8)
		goto fallback;
	    nv = cur;
	    if (nv.type == MN_INTEGER)
		nv.u.l = is_inc ? (zlong)((zulong)nv.u.l + 1U) : (zlong)((zulong)nv.u.l - 1U);
	    else
		nv.u.d = is_inc ? (nv.u.d + 1.0) : (nv.u.d - 1.0);
	    if (!psh_num_arr_write(pm, idx, nv, &orig_len, &prev_tag, &prev_val))
		goto fallback;
	    if (!(bc->flags & MBC_F_SAFE_SINGLE_END)) {
		arr_undo[arr_undo_n].pm = pm;
		arr_undo[arr_undo_n].idx = idx;
		arr_undo[arr_undo_n].orig_len = orig_len;
		arr_undo[arr_undo_n].prev_tag = prev_tag;
		arr_undo[arr_undo_n].prev_val = prev_val;
		arr_undo_n++;
	    }
	    stk[top] = (op_code == MBC_PREINC_ARR || op_code == MBC_PREDEC_ARR) ? nv : cur;
	    break;
	}
	case MBC_C_ADD_ARR:
	case MBC_C_SUB_ARR:
	case MBC_C_MUL_ARR:
	case MBC_C_DIV_ARR:
	case MBC_C_MOD_ARR: {
	    Param pm = pms_cached ? pms[arg] : mbc_get_writable_arr(vw, pms, arg);
	    mnumber rhs = stk[top--], cur, res;
	    zlong idx;
	    size_t orig_len = 0;
	    unsigned char prev_tag = 0;
	    mnumber prev_val;
	    if (!pm || !mbc_to_zlong_safe(stk[top], &idx) ||
		!psh_num_arr_read(pm, idx, &cur))
		goto fallback;
	    if (!(bc->flags & MBC_F_SAFE_SINGLE_END) && arr_undo_n >= 8)
		goto fallback;
	    if (cur.type == MN_INTEGER && rhs.type == MN_INTEGER) {
		res.type = MN_INTEGER;
		if (op_code == MBC_C_ADD_ARR)
		    res.u.l = (zlong)((zulong)cur.u.l + (zulong)rhs.u.l);
		else if (op_code == MBC_C_SUB_ARR)
		    res.u.l = (zlong)((zulong)cur.u.l - (zulong)rhs.u.l);
		else if (op_code == MBC_C_MUL_ARR)
		    res.u.l = (zlong)((zulong)cur.u.l * (zulong)rhs.u.l);
		else if (op_code == MBC_C_DIV_ARR) {
		    if (rhs.u.l == 0) goto fallback;
		    res.u.l = (rhs.u.l == -1) ? (zlong)(-(zulong)cur.u.l) : (cur.u.l / rhs.u.l);
		} else {
		    if (rhs.u.l == 0) goto fallback;
		    res.u.l = (rhs.u.l == -1) ? 0 : (cur.u.l % rhs.u.l);
		}
	    } else {
		double da = (cur.type == MN_INTEGER) ? (double)cur.u.l : cur.u.d;
		double db = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
		res.type = MN_FLOAT;
		if (op_code == MBC_C_ADD_ARR) res.u.d = da + db;
		else if (op_code == MBC_C_SUB_ARR) res.u.d = da - db;
		else if (op_code == MBC_C_MUL_ARR) res.u.d = da * db;
		else if (op_code == MBC_C_DIV_ARR) {
		    if (db == 0.0) goto fallback;
		    res.u.d = da / db;
		} else {
		    if (db == 0.0) goto fallback;
		    res.u.d = psh_fmod(da, db);
		}
	    }
	    if (!psh_num_arr_write(pm, idx, res, &orig_len, &prev_tag, &prev_val))
		goto fallback;
	    if (!(bc->flags & MBC_F_SAFE_SINGLE_END)) {
		arr_undo[arr_undo_n].pm = pm;
		arr_undo[arr_undo_n].idx = idx;
		arr_undo[arr_undo_n].orig_len = orig_len;
		arr_undo[arr_undo_n].prev_tag = prev_tag;
		arr_undo[arr_undo_n].prev_val = prev_val;
		arr_undo_n++;
	    }
	    stk[top] = res;
	    break;
	}
	case MBC_CALL_FUNC: {
	    unsigned fid = arg >> 2;
	    int argc = (int)(arg & 3U);
	    const char *fname = vw->var_buf + vw->var_off[fid];
	    MathFunc f = getmathfunc((char *)fname, 0);
	    mnumber res;
	    if (!f || (f->flags & (MFF_STR | MFF_USERFUNC)) ||
		argc < f->minargs || (f->maxargs >= 0 && argc > f->maxargs))
		goto fallback;
	    res = f->nfunc((char *)fname, argc, &stk[top - argc + 1], f->funcid);
	    if (errflag) {
		unqueue_signals();
		if (!mlevel)
		    lastbase = -1;
		*out = zero_mnumber;
		return 1;
	    }
	    top -= argc - 1;
	    stk[top] = res;
	    break;
	}
	default:
	    goto fallback;
	}
    }

    if (!pms_cached && bc->nvars > 0 &&
	!isset(WARNNESTEDVAR) && !isset(KSHARRAYS)) {
	int can_cache = 1;
	for (vi = 0; vi < bc->nvars; vi++) {
	    if (bc->func_mask & (1U << vi))
		continue;
	    if (!pms[vi]) {
		can_cache = 0;
		break;
	    }
	    if (bc->write_mask & (1U << vi)) {
		if (bc->arr_mask & (1U << vi)) {
		    if (!mbc_is_writable_arr(pms[vi])) {
			can_cache = 0;
			break;
		    }
		} else if (!mbc_is_writable_num(pms[vi])) {
		    can_cache = 0;
		    break;
		}
	    }
	}
	if (can_cache) {
	    for (vi = 0; vi < bc->nvars; vi++)
		vw->pms[vi] = pms[vi];
	    bc->param_gen = psh_param_struct_gen;
	    bc->param_level = locallevel;
	    bc->param_mode = 2;
	}
    }

    unqueue_signals();
    if (!mlevel)
	lastbase = -1;
    *out = stk[0];
    return 1;

fallback:
    if (saved_orig) {
	for (vi = 0; vi < bc->nvars; vi++) {
	    if ((bc->write_mask & (1U << vi)) &&
		!(bc->arr_mask & (1U << vi))) {
		if (orig_nums[vi].type == MN_INTEGER)
		    pms[vi]->u.val = orig_nums[vi].u.l;
		else
		    pms[vi]->u.dval = orig_nums[vi].u.d;
	    }
	}
    }
    while (arr_undo_n > 0) {
	--arr_undo_n;
	psh_num_arr_rollback(arr_undo[arr_undo_n].pm, arr_undo[arr_undo_n].idx,
			     arr_undo[arr_undo_n].orig_len,
			     arr_undo[arr_undo_n].prev_tag,
			     arr_undo[arr_undo_n].prev_val);
    }
    if (demote) {
	bc->valid = 2;
	bc->param_gen = 0;
	if (se)
	    se->tier = MBC_TIER_NEG;
    }
    unqueue_signals();
    return 0;
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("no-crossjumping")))
#endif
static int
mbc_exec_vm(const struct mbc_view *vw, struct mbc_site_entry *se, mnumber *out)
{
    struct mbc_hdr *bc = vw->h;
    Param pms_buf[MBC_MAX_VARS];
    int pms_cached = (bc->param_gen == psh_param_struct_gen &&
		      bc->param_level == locallevel &&
		      bc->param_mode == 1 &&
		      !isset(WARNNESTEDVAR) && !isset(KSHARRAYS));
    Param *pms = pms_cached ? vw->pms : pms_buf;
    zlong orig_vals[MBC_MAX_VARS];
    zlong stk[MBC_STACK_SZ];
    int top = -1;
    const unsigned short *ip = vw->ops;
    unsigned vi, arg;
    unsigned short ins;
    int demote = 0, wrote = 0, saved_orig = 0, promote_mixed = 0;

    if (!pms_cached) {
	for (vi = 0; vi < bc->nvars; vi++)
	    pms[vi] = NULL;
    }

    queue_signals();

    /* For multi-write expressions, pre-verify every variable and save
     * original write targets before op 0 so bail-out restores atomically. */
    if ((bc->flags & MBC_F_HAS_WRITE) && !(bc->flags & MBC_F_SAFE_SINGLE_END)) {
	if (pms_cached) {
	    for (vi = 0; vi < bc->nvars; vi++) {
		if (bc->write_mask & (1U << vi))
		    orig_vals[vi] = pms[vi]->u.val;
	    }
	} else {
	    for (vi = 0; vi < bc->nvars; vi++) {
		if (bc->arr_mask & (1U << vi)) {
		    if (!mbc_get_readable_arr(vw, pms, vi))
			goto fallback;
		} else if (bc->write_mask & (1U << vi)) {
		    if (!mbc_get_writable_int(vw, pms, vi)) {
			demote = 1;
			goto fallback;
		    }
		    orig_vals[vi] = pms[vi]->u.val;
		} else {
		    zlong dummy;
		    if (!mbc_read_var(vw, pms, vi, &dummy)) {
			demote = 1;
			goto fallback;
		    }
		}
	    }
	}
	saved_orig = 1;
    }

#if defined(__GNUC__) && !defined(__STRICT_ANSI__)
    {
	static const void *const jt[] = {
	    [MBC_HALT]        = &&L_HALT,
	    [MBC_PUSH_CONST]  = &&L_PUSH_CONST,
	    [MBC_PUSH_FCONST] = &&L_BAD,
	    [MBC_LOAD_VAR]    = &&L_LOAD_VAR,
	    [MBC_STORE_VAR]   = &&L_STORE_VAR,
	    [MBC_PREINC]      = &&L_PREINC,
	    [MBC_PREDEC]      = &&L_PREDEC,
	    [MBC_POSTINC]     = &&L_POSTINC,
	    [MBC_POSTDEC]     = &&L_POSTDEC,
	    [MBC_C_ADD]       = &&L_C_ADD,
	    [MBC_C_SUB]       = &&L_C_SUB,
	    [MBC_C_MUL]       = &&L_C_MUL,
	    [MBC_C_DIV]       = &&L_C_DIV,
	    [MBC_C_MOD]       = &&L_C_MOD,
	    [MBC_C_AND]       = &&L_C_AND,
	    [MBC_C_XOR]       = &&L_C_XOR,
	    [MBC_C_OR]        = &&L_C_OR,
	    [MBC_C_SHL]       = &&L_C_SHL,
	    [MBC_C_SHR]       = &&L_C_SHR,
	    [MBC_NEG]         = &&L_NEG,
	    [MBC_NOT]         = &&L_NOT,
	    [MBC_COMP]        = &&L_COMP,
	    [MBC_TOBOOL]      = &&L_TOBOOL,
	    [MBC_POP]         = &&L_POP,
	    [MBC_ADD]         = &&L_ADD,
	    [MBC_SUB]         = &&L_SUB,
	    [MBC_MUL]         = &&L_MUL,
	    [MBC_DIV]         = &&L_DIV,
	    [MBC_MOD]         = &&L_MOD,
	    [MBC_AND]         = &&L_AND,
	    [MBC_XOR]         = &&L_XOR,
	    [MBC_OR]          = &&L_OR,
	    [MBC_SHL]         = &&L_SHL,
	    [MBC_SHR]         = &&L_SHR,
	    [MBC_LES]         = &&L_LES,
	    [MBC_LEQ]         = &&L_LEQ,
	    [MBC_GRE]         = &&L_GRE,
	    [MBC_GEQ]         = &&L_GEQ,
	    [MBC_DEQ]         = &&L_DEQ,
	    [MBC_NEQ]         = &&L_NEQ,
	    [MBC_DXOR]        = &&L_DXOR,
	    [MBC_POWER]       = &&L_POWER,
	    [MBC_JZ_KEEP]     = &&L_JZ_KEEP,
	    [MBC_JNZ_ONE]     = &&L_JNZ_ONE,
	    [MBC_JZ_POP]      = &&L_JZ_POP,
	    [MBC_JMP]         = &&L_JMP,
	    [MBC_LOAD_ARR]    = &&L_LOAD_ARR,
	    [MBC_CALL_FUNC]   = &&L_BAD,
	    [MBC_STORE_ARR]   = &&L_BAD,
	    [MBC_PREINC_ARR]  = &&L_BAD,
	    [MBC_PREDEC_ARR]  = &&L_BAD,
	    [MBC_POSTINC_ARR] = &&L_BAD,
	    [MBC_POSTDEC_ARR] = &&L_BAD,
	    [MBC_C_ADD_ARR]   = &&L_BAD,
	    [MBC_C_SUB_ARR]   = &&L_BAD,
	    [MBC_C_MUL_ARR]   = &&L_BAD,
	    [MBC_C_DIV_ARR]   = &&L_BAD,
	    [MBC_C_MOD_ARR]   = &&L_BAD
	};
#define MBC_DISPATCH() do { ins = *ip++; arg = ins & 0xffU; goto *jt[ins >> 8]; } while (0)
#define MBC_WPM() (pms_cached ? pms[arg] : mbc_get_writable_int(vw, pms, arg))

	MBC_DISPATCH();

L_PUSH_CONST:
	stk[++top] = vw->consts[arg].l;
	MBC_DISPATCH();
L_LOAD_VAR: {
	Param pm = pms[arg];
	if (pm) {
	    stk[++top] = pm->u.val;
	} else {
	    zlong v;
	    if (!mbc_read_var(vw, pms, arg, &v)) { demote = 1; goto fallback; }
	    stk[++top] = v;
	}
	MBC_DISPATCH();
}
L_STORE_VAR: {
	Param pm = MBC_WPM();
	if (!pm) { demote = 1; goto fallback; }
	pm->u.val = stk[top];
	wrote = 1;
	MBC_DISPATCH();
}
L_PREINC: {
	Param pm = MBC_WPM();
	zlong v;
	if (!pm) { demote = 1; goto fallback; }
	v = (zlong)((zulong)pm->u.val + 1U);
	pm->u.val = v;
	wrote = 1;
	stk[++top] = v;
	MBC_DISPATCH();
}
L_PREDEC: {
	Param pm = MBC_WPM();
	zlong v;
	if (!pm) { demote = 1; goto fallback; }
	v = (zlong)((zulong)pm->u.val - 1U);
	pm->u.val = v;
	wrote = 1;
	stk[++top] = v;
	MBC_DISPATCH();
}
L_POSTINC: {
	Param pm = MBC_WPM();
	zlong v;
	if (!pm) { demote = 1; goto fallback; }
	v = pm->u.val;
	pm->u.val = (zlong)((zulong)v + 1U);
	wrote = 1;
	stk[++top] = v;
	MBC_DISPATCH();
}
L_POSTDEC: {
	Param pm = MBC_WPM();
	zlong v;
	if (!pm) { demote = 1; goto fallback; }
	v = pm->u.val;
	pm->u.val = (zlong)((zulong)v - 1U);
	wrote = 1;
	stk[++top] = v;
	MBC_DISPATCH();
}
L_C_ADD: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = (zlong)((zulong)pm->u.val + (zulong)stk[top]);
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_SUB: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = (zlong)((zulong)pm->u.val - (zulong)stk[top]);
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_MUL: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = (zlong)((zulong)pm->u.val * (zulong)stk[top]);
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_DIV: {
	Param pm;
	zlong b = stk[top], res;
	if (b == 0) goto fallback;
	pm = MBC_WPM();
	if (!pm) { demote = 1; goto fallback; }
	res = (b == -1) ? (zlong)(-(zulong)pm->u.val) : (pm->u.val / b);
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_MOD: {
	Param pm;
	zlong b = stk[top], res;
	if (b == 0) goto fallback;
	pm = MBC_WPM();
	if (!pm) { demote = 1; goto fallback; }
	res = (b == -1) ? 0 : (pm->u.val % b);
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_AND: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = pm->u.val & stk[top];
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_XOR: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = pm->u.val ^ stk[top];
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_OR: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = pm->u.val | stk[top];
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_SHL: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = pm->u.val << stk[top];
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_C_SHR: {
	Param pm = MBC_WPM();
	zlong res;
	if (!pm) { demote = 1; goto fallback; }
	res = pm->u.val >> stk[top];
	pm->u.val = res;
	wrote = 1;
	stk[top] = res;
	MBC_DISPATCH();
}
L_NEG:
	stk[top] = (zlong)(-(zulong)stk[top]);
	MBC_DISPATCH();
L_NOT:
	stk[top] = !stk[top];
	MBC_DISPATCH();
L_COMP:
	stk[top] = ~stk[top];
	MBC_DISPATCH();
L_TOBOOL:
	stk[top] = (stk[top] != 0);
	MBC_DISPATCH();
L_POP:
	top--;
	MBC_DISPATCH();
L_ADD:
	top--;
	stk[top] = (zlong)((zulong)stk[top] + (zulong)stk[top + 1]);
	MBC_DISPATCH();
L_SUB:
	top--;
	stk[top] = (zlong)((zulong)stk[top] - (zulong)stk[top + 1]);
	MBC_DISPATCH();
L_MUL:
	top--;
	stk[top] = (zlong)((zulong)stk[top] * (zulong)stk[top + 1]);
	MBC_DISPATCH();
L_DIV: {
	zlong b = stk[top--];
	if (b == 0) goto fallback;
	stk[top] = (b == -1) ? (zlong)(-(zulong)stk[top]) : (stk[top] / b);
	MBC_DISPATCH();
}
L_MOD: {
	zlong b = stk[top--];
	if (b == 0) goto fallback;
	stk[top] = (b == -1) ? 0 : (stk[top] % b);
	MBC_DISPATCH();
}
L_AND:
	top--;
	stk[top] &= stk[top + 1];
	MBC_DISPATCH();
L_XOR:
	top--;
	stk[top] ^= stk[top + 1];
	MBC_DISPATCH();
L_OR:
	top--;
	stk[top] |= stk[top + 1];
	MBC_DISPATCH();
L_SHL:
	top--;
	stk[top] = stk[top] << stk[top + 1];
	MBC_DISPATCH();
L_SHR:
	top--;
	stk[top] = stk[top] >> stk[top + 1];
	MBC_DISPATCH();
L_LES:
	top--;
	stk[top] = (zlong)(stk[top] < stk[top + 1]);
	MBC_DISPATCH();
L_LEQ:
	top--;
	stk[top] = (zlong)(stk[top] <= stk[top + 1]);
	MBC_DISPATCH();
L_GRE:
	top--;
	stk[top] = (zlong)(stk[top] > stk[top + 1]);
	MBC_DISPATCH();
L_GEQ:
	top--;
	stk[top] = (zlong)(stk[top] >= stk[top + 1]);
	MBC_DISPATCH();
L_DEQ:
	top--;
	stk[top] = (zlong)(stk[top] == stk[top + 1]);
	MBC_DISPATCH();
L_NEQ:
	top--;
	stk[top] = (zlong)(stk[top] != stk[top + 1]);
	MBC_DISPATCH();
L_DXOR:
	top--;
	stk[top] = (zlong)((stk[top] && !stk[top + 1]) ||
			   (!stk[top] && stk[top + 1]));
	MBC_DISPATCH();
L_POWER: {
	zlong exp = stk[top--];
	zulong res = 1, b = (zulong)stk[top];
	if (exp < 0 || exp > 62) goto fallback;
	while (exp > 0) {
	    if (exp & 1) res *= b;
	    exp >>= 1;
	    if (exp) b *= b;
	}
	stk[top] = (zlong)res;
	MBC_DISPATCH();
}
L_JZ_KEEP:
	if (!stk[top]) ip = vw->ops + arg;
	else top--;
	MBC_DISPATCH();
L_JNZ_ONE:
	if (stk[top]) { stk[top] = 1; ip = vw->ops + arg; }
	else top--;
	MBC_DISPATCH();
L_JZ_POP:
	if (!stk[top--]) ip = vw->ops + arg;
	MBC_DISPATCH();
L_JMP:
	ip = vw->ops + arg;
	MBC_DISPATCH();
L_LOAD_ARR: {
	Param pm = pms_cached ? pms[arg] : mbc_get_readable_arr(vw, pms, arg);
	mnumber mv;
	if (!pm || !psh_num_arr_read(pm, stk[top], &mv))
	    goto fallback;
	if (mv.type != MN_INTEGER) {
	    promote_mixed = 1;
	    goto fallback;
	}
	stk[top] = mv.u.l;
	MBC_DISPATCH();
}
L_BAD:
	goto fallback;
L_HALT:
	;
#undef MBC_DISPATCH
#undef MBC_WPM
    }
#else
    while ((ins = *ip++) != MBC_HALT) {
	unsigned op_code = ins >> 8;
	arg = ins & 0xffU;
	switch (op_code) {
	case MBC_PUSH_CONST:
	    stk[++top] = vw->consts[arg].l;
	    break;
	case MBC_LOAD_VAR: {
	    Param pm = pms[arg];
	    if (pm) {
		stk[++top] = pm->u.val;
	    } else {
		zlong v;
		if (!mbc_read_var(vw, pms, arg, &v)) { demote = 1; goto fallback; }
		stk[++top] = v;
	    }
	    break;
	}
	default:
	    goto fallback;
	}
    }
#endif

    if (!pms_cached && bc->nvars > 0 &&
	!isset(WARNNESTEDVAR) && !isset(KSHARRAYS)) {
	int can_cache = 1;
	for (vi = 0; vi < bc->nvars; vi++) {
	    if (!pms[vi]) {
		can_cache = 0;
		break;
	    }
	    if ((bc->write_mask & (1U << vi)) && !mbc_is_writable_int(pms[vi])) {
		can_cache = 0;
		break;
	    }
	}
	if (can_cache) {
	    for (vi = 0; vi < bc->nvars; vi++)
		vw->pms[vi] = pms[vi];
	    bc->param_gen = psh_param_struct_gen;
	    bc->param_level = locallevel;
	    bc->param_mode = 1;
	}
    }

    unqueue_signals();
    if (!mlevel)
	lastbase = -1;
    out->type = MN_INTEGER;
    out->u.l = stk[0];
    return 1;

fallback:
    if (saved_orig) {
	for (vi = 0; vi < bc->nvars; vi++) {
	    if (bc->write_mask & (1U << vi))
		pms[vi]->u.val = orig_vals[vi];
	}
	wrote = 0;
    }
    if ((demote || promote_mixed) && !wrote) {
	/* Upgrade cleanly to mixed int/float VM before demoting. */
	bc->flags |= MBC_F_MIXED;
	bc->param_gen = 0;
	unqueue_signals();
	return mbc_exec_vm_mixed(vw, se, out);
    }
    if (demote) {
	bc->valid = 2;
	bc->param_gen = 0;
	if (se)
	    se->tier = MBC_TIER_NEG;
    }
    unqueue_signals();
    return 0;
}

static inline int
mbc_dispatch_vm(const struct mbc_view *vw, struct mbc_site_entry *se,
		mnumber *out)
{
    if (vw->h->flags & MBC_F_MIXED)
	return mbc_exec_vm_mixed(vw, se, out);
    return mbc_exec_vm(vw, se, out);
}

static int
mbc_eval_with_site(const char *s, int no_comma, Wordcode site,
		   mnumber *out, unsigned *out_len)
{
    unsigned h, len, slot;
    unsigned char tier;
    int cprec;
    struct mbc_view vw;
    struct mbc_hdr *bc;
    struct mbc_site_entry *se = NULL;

    if (errflag || noeval || mlevel >= MAX_MLEVEL ||
	!isset(EXECOPT) || isset(FORCEFLOAT) ||
	isset(OCTALZEROES) || isset(ALLEXPORT) ||
	!(paramtab == realparamtab &&
	  paramtab->getnode == psh_std_getparamnode &&
	  paramtab->hash == hasher &&
	  paramtab->cmpnodes == strcmp))
	return 0;

    cprec = isset(CPRECEDENCES) ? 1 : 0;

    if (site) {
	if (!mbc_site_cache)
	    mbc_site_cache = (struct mbc_site_entry *)
		psh_lazy_calloc(MBC_SITE_CACHE_SIZE, sizeof(*mbc_site_cache));
	if (mbc_site_cache) {
	    se = &mbc_site_cache[mbc_site_index(site)];
	    if (se->site == site && se->gen == psh_eprog_gen &&
		se->cprec == (unsigned char)cprec) {
		if (se->tier == MBC_TIER_NEG)
		    return 0;
		if (se->tier == MBC_TIER_SMALL)
		    mbc_view_small(&vw, se->slot);
		else if (se->tier == MBC_TIER_LARGE)
		    mbc_view_large(&vw, se->slot);
		else
		    goto slow_hash;
		if (vw.h->valid == 1 && vw.h->epoch == se->bc_epoch) {
		    if (no_comma && (vw.h->flags & MBC_F_HAS_COMMA))
			return 0;
		    if (mbc_dispatch_vm(&vw, se, out)) {
			if (out_len)
			    *out_len = vw.h->src_len;
			return 1;
		    }
		    return 0;
		}
	    }
	}
    }

slow_hash:
    if (!mbc_table_ready)
	mbc_init_table();

    h = 2166136261U ^ (unsigned)cprec;
    {
	const unsigned char *p = (const unsigned char *)s;
	const unsigned char *end = p + MBC_LARGE_SRC;
	unsigned char ch;
	while (p < end && (ch = *p)) {
	    if (mbc_bad_char[ch]) {
		if (se) {
		    se->site = site;
		    se->gen = psh_eprog_gen;
		    se->bc_epoch = 0;
		    se->cprec = (unsigned char)cprec;
		    se->tier = MBC_TIER_NEG;
		}
		return 0;
	    }
	    h = (h ^ ch) * 16777619U;
	    p++;
	}
	if (p == end) {
	    if (se) {
		se->site = site;
		se->gen = psh_eprog_gen;
		se->bc_epoch = 0;
		se->cprec = (unsigned char)cprec;
		se->tier = MBC_TIER_NEG;
	    }
	    return 0;
	}
	len = (unsigned)(p - (const unsigned char *)s);
    }
    if (!len)
	return 0;

    {
	int hit = 0;
	if (len <= MBC_SMALL_SRC) {
	    unsigned set, base;
	    if (!mbc_small) {
		mbc_small = (struct math_bc_small *)
		    psh_lazy_calloc(MBC_SMALL_CACHE_SIZE, sizeof(*mbc_small));
		if (!mbc_small)
		    return 0;
	    }
	    tier = MBC_TIER_SMALL;
	    set = (h ^ (h >> 8)) & ((MBC_SMALL_CACHE_SIZE >> 1) - 1);
	    base = set << 1;
	    if (mbc_small[base].h.valid &&
		mbc_small[base].h.src_len == (unsigned short)len &&
		mbc_small[base].h.hash == h &&
		mbc_small[base].h.cprec == (unsigned char)cprec &&
		memcmp(mbc_small[base].src, s, len) == 0) {
		slot = base;
		hit = 1;
	    } else if (mbc_small[base + 1].h.valid &&
		       mbc_small[base + 1].h.src_len == (unsigned short)len &&
		       mbc_small[base + 1].h.hash == h &&
		       mbc_small[base + 1].h.cprec == (unsigned char)cprec &&
		       memcmp(mbc_small[base + 1].src, s, len) == 0) {
		slot = base + 1;
		hit = 1;
	    } else if (!mbc_small[base].h.valid) {
		slot = base;
	    } else if (!mbc_small[base + 1].h.valid) {
		slot = base + 1;
	    } else {
		unsigned v = mbc_small_victim[set] ^= 1;
		slot = base + v;
	    }
	    mbc_view_small(&vw, slot);
	} else {
	    unsigned set, base;
	    if (!mbc_large) {
		mbc_large = (struct math_bc_large *)
		    psh_lazy_calloc(MBC_LARGE_CACHE_SIZE, sizeof(*mbc_large));
		if (!mbc_large)
		    return 0;
	    }
	    tier = MBC_TIER_LARGE;
	    set = (h ^ (h >> 5)) & ((MBC_LARGE_CACHE_SIZE >> 1) - 1);
	    base = set << 1;
	    if (mbc_large[base].h.valid &&
		mbc_large[base].h.src_len == (unsigned short)len &&
		mbc_large[base].h.hash == h &&
		mbc_large[base].h.cprec == (unsigned char)cprec &&
		memcmp(mbc_large[base].src, s, len) == 0) {
		slot = base;
		hit = 1;
	    } else if (mbc_large[base + 1].h.valid &&
		       mbc_large[base + 1].h.src_len == (unsigned short)len &&
		       mbc_large[base + 1].h.hash == h &&
		       mbc_large[base + 1].h.cprec == (unsigned char)cprec &&
		       memcmp(mbc_large[base + 1].src, s, len) == 0) {
		slot = base + 1;
		hit = 1;
	    } else if (!mbc_large[base].h.valid) {
		slot = base;
	    } else if (!mbc_large[base + 1].h.valid) {
		slot = base + 1;
	    } else {
		unsigned v = mbc_large_victim[set] ^= 1;
		slot = base + v;
	    }
	    mbc_view_large(&vw, slot);
	}
	bc = vw.h;

	if (!hit) {
	    if (!mbc_compile(&vw, s, len, h, cprec)) {
		if (se) {
		    se->site = site;
		    se->gen = psh_eprog_gen;
		    se->bc_epoch = 0;
		    se->cprec = (unsigned char)cprec;
		    se->tier = MBC_TIER_NEG;
		}
		return 0;
	    }
	} else if (bc->valid != 1) {
	    if (se) {
		se->site = site;
		se->gen = psh_eprog_gen;
		se->bc_epoch = 0;
		se->cprec = (unsigned char)cprec;
		se->tier = MBC_TIER_NEG;
	    }
	    return 0;
	}
    }

    if (se) {
	se->site = site;
	se->gen = psh_eprog_gen;
	se->bc_epoch = bc->epoch;
	se->cprec = (unsigned char)cprec;
	se->tier = tier;
	se->slot = (unsigned char)slot;
    }

    if (no_comma && (bc->flags & MBC_F_HAS_COMMA))
	return 0;

    if (mbc_dispatch_vm(&vw, se, out)) {
	if (out_len)
	    *out_len = len;
	return 1;
    }
    return 0;
}

static inline int
mbc_eval(const char *s, int no_comma, mnumber *out, unsigned *out_len)
{
    return mbc_eval_with_site(s, no_comma, NULL, out, out_len);
}

/* Fast pointer-keyed entry for literal wordcode (( ... )) sites. */
/**/
int
matheval_site(Wordcode site, mnumber *out)
{
    struct mbc_site_entry *se;
    struct mbc_view vw;
    int cprec;

    if (!mbc_site_cache || errflag || noeval || mlevel >= MAX_MLEVEL ||
	!isset(EXECOPT) || isset(FORCEFLOAT) ||
	isset(OCTALZEROES) || isset(ALLEXPORT) ||
	!(paramtab == realparamtab &&
	  paramtab->getnode == psh_std_getparamnode &&
	  paramtab->hash == hasher &&
	  paramtab->cmpnodes == strcmp))
	return 0;

    cprec = isset(CPRECEDENCES) ? 1 : 0;
    se = &mbc_site_cache[mbc_site_index(site)];
    if (se->site != site || se->gen != psh_eprog_gen ||
	se->cprec != (unsigned char)cprec)
	return 0;
    if (se->tier == MBC_TIER_SMALL)
	mbc_view_small(&vw, se->slot);
    else if (se->tier == MBC_TIER_LARGE)
	mbc_view_large(&vw, se->slot);
    else
	return 0;
    if (vw.h->valid != 1 || vw.h->epoch != se->bc_epoch)
	return 0;
    if (!mlevel)
	outputradix = outputunderscore = 0;
    if (mbc_dispatch_vm(&vw, se, out)) {
	lastmathval = *out;
	return 1;
    }
    return 0;
}

/*
 * Fast exact IEEE-754 binary64 decimal float parser (Clinger + Eisel-Lemire):
 * 1) Zero and integer-valued floats with <=15 significant digits (e.g. 0.0,
 *    17.0) convert directly via (double)sig with zero rounding-mode dependence.
 * 2) Under FE_TONEAREST, Clinger's exact single-rounding double path handles
 *    sig <= 2^53-1 and -22 <= exp10 <= 22 in one IEEE-754 op, and the 128-bit
 *    Eisel-Lemire algorithm handles 1..19 significant digits across normal
 *    exponents [-325, +325] (including scientific notation) with zero heap
 *    allocations and zero glibc strtod_l / str_to_mpn overhead.
 * 3) Rare halfway ambiguities, >19 significant digits, subnormals, overflows,
 *    and non-FE_TONEAREST modes return 0 to fall back cleanly to math_strtod().
 */
static const double psh_pow10_exact[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10,
    1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

static double math_strtod(char *text, char **end);

static int
psh_fast_parse_ufloat(const char **pp, double *out, int *round_sensitive)
{
    const char *p = *pp;
    uint64_t sig = 0;
    int sig_digits = 0;
    int total_digits = 0;
    int exp10 = 0;
    int saw_dot = 0;
    int saw_exp = 0;
    int truncated = 0;

#ifdef PSH_MATH_LOCALE_OBJECT
    if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE)
	return 0;
#endif

    while ((unsigned char)(*p - '0') <= 9U) {
	unsigned d = (unsigned)(*p - '0');
	total_digits++;
	if (sig || d) {
	    if (sig_digits < 19) {
		sig = sig * 10ULL + d;
		sig_digits++;
	    } else {
		if (exp10 < 100000)
		    exp10++;
		if (d)
		    truncated = 1;
	    }
	}
	p++;
    }
    if (*p == '.') {
	saw_dot = 1;
	p++;
	while ((unsigned char)(*p - '0') <= 9U) {
	    unsigned d = (unsigned)(*p - '0');
	    total_digits++;
	    if (sig_digits < 19) {
		if (sig || d) {
		    sig = sig * 10ULL + d;
		    sig_digits++;
		}
		if (exp10 > -100000)
		    exp10--;
	    } else if (d) {
		truncated = 1;
	    }
	    p++;
	}
    }
    if (!total_digits)
	return 0;
    if (*p == 'e' || *p == 'E') {
	const char *ep = p + 1;
	int eneg = 0;
	int eval = 0;
	int edigits = 0;
	if (*ep == '+' || *ep == '-') {
	    eneg = (*ep == '-');
	    ep++;
	}
	while ((unsigned char)(*ep - '0') <= 9U) {
	    if (eval < 10000)
		eval = eval * 10 + (*ep - '0');
	    edigits++;
	    ep++;
	}
	if (!edigits)
	    return 0;
	saw_exp = 1;
	exp10 += eneg ? -eval : eval;
	p = ep;
    }
    if (!saw_dot && !saw_exp)
	return 0;
    if (*p == '.' || *p == '_' || *p == '#')
	return 0;

    if (sig == 0) {
	*pp = p;
	*out = 0.0;
	*round_sensitive = 0;
	return 1;
    }
    if (truncated)
	return 0;

    /* Exact integer value: independent of rounding mode */
    if (exp10 == 0 && sig <= 9007199254740991ULL) {
	*pp = p;
	*out = (double)sig;
	*round_sensitive = 0;
	return 1;
    }

    if (psh_fegetround() != FE_TONEAREST)
	return 0;
    *round_sensitive = 1;

    /* Fast path 1: Clinger exact single-rounding double arithmetic */
    if (sig <= 9007199254740991ULL && exp10 >= -22 && exp10 <= 22) {
	*pp = p;
	*out = (exp10 >= 0) ? ((double)sig * psh_pow10_exact[exp10])
			    : ((double)sig / psh_pow10_exact[-exp10]);
	return 1;
    }

#if defined(__SIZEOF_INT128__)
    /* Fast path 2: Eisel-Lemire 128-bit exact binary64 conversion */
    if (exp10 >= PSH_POW10_QMIN && exp10 <= PSH_POW10_QMAX) {
	const struct psh_pow10_entry *ent =
	    &psh_pow10_tab[exp10 - PSH_POW10_QMIN];
	int lz = __builtin_clzll(sig);
	uint64_t norm = sig << lz;
	unsigned __int128 prod_hi = (unsigned __int128)norm * ent->hi;
	unsigned __int128 prod_lo = (unsigned __int128)norm * ent->lo;
	unsigned __int128 upper = prod_hi + (prod_lo >> 64);
	int msb = (int)(upper >> 127);
	uint64_t hi64 = (uint64_t)(upper >> 64);
	uint64_t lo64 = (uint64_t)upper;
	unsigned hi_rem_bits = (unsigned)(9 + msb);
	uint64_t hi_mask = (1ULL << hi_rem_bits) - 1ULL;
	uint64_t hi_rem = hi64 & hi_mask;

	if ((hi_rem == 0 && lo64 == 0) ||
	    (hi_rem == hi_mask && lo64 >= UINT64_MAX - 1ULL))
	    return 0;

	{
	    uint64_t sig54 = hi64 >> hi_rem_bits;
	    uint64_t sig53 = (sig54 >> 1) + (sig54 & 1ULL);
	    int biased_exp = (int)ent->p2 + 1086 + msb - lz;
	    if (sig53 == (1ULL << 53)) {
		sig53 >>= 1;
		biased_exp++;
	    }
	    if (biased_exp <= 0 || biased_exp >= 2047)
		return 0;
	    {
		uint64_t bits = ((uint64_t)biased_exp << 52) |
				(sig53 & ((1ULL << 52) - 1ULL));
		double dv;
		memcpy(&dv, &bits, sizeof(dv));
		*pp = p;
		*out = dv;
		return 1;
	    }
	}
    }
#endif
    return 0;
}

/*
 * Get a number from a variable.
 * Try to be clever about reusing subscripts by caching the Value structure.
 */
static mnumber
getmathparam(struct mathvalue *mptr, int keep)
{
    mnumber result;
    struct value scratch;
    Value v = mptr->pval;

    if (!v) {
	char *s;
	if (mptr->lval_len > 0) {
	    char name[64];
	    Param pm;
	    memcpy(name, mptr->lval, (size_t)mptr->lval_len);
	    name[mptr->lval_len] = '\0';
	    pm = (Param) paramtab->getnode(paramtab, name);
	    if (pm && !(pm->node.flags & PM_UNSET)) {
		int pmt = PM_TYPE(pm->node.flags);
		if (pmt == PM_INTEGER) {
		    zlong lv = (pm->gsu.i == &stdinteger_gsu) ?
			pm->u.val : pm->gsu.i->getfn(pm);
		    if (keep)
			mptr->cached_pm = pm;
		    if (isset(FORCEFLOAT)) {
			result.type = MN_FLOAT;
			result.u.d = (double)lv;
		    } else {
			result.type = MN_INTEGER;
			result.u.l = lv;
		    }
		    return result;
		}
		if (pmt == PM_FFLOAT || pmt == PM_EFLOAT) {
		    result.type = MN_FLOAT;
		    result.u.d = (pm->gsu.f == &stdfloat_gsu) ?
			pm->u.dval : pm->gsu.f->getfn(pm);
		    if (keep)
			mptr->cached_pm = pm;
		    return result;
		}
		if (pmt == PM_SCALAR && pm->gsu.s == &stdscalar_gsu &&
		    mlevel < MAX_MLEVEL) {
		    const char *sv = pm->u.str;
		    zlong lv;
		    if (!sv || !*sv) {
			if (keep)
			    mptr->cached_pm = pm;
			if (isset(FORCEFLOAT)) {
			    result.type = MN_FLOAT;
			    result.u.d = 0.0;
			    return result;
			}
			return zero_mnumber;
		    }
		    if (math_parse_plain_decimal(sv, &lv)) {
			if (keep)
			    mptr->cached_pm = pm;
			if (isset(FORCEFLOAT)) {
			    result.type = MN_FLOAT;
			    result.u.d = (double)lv;
			} else {
			    result.type = MN_INTEGER;
			    result.u.l = lv;
			}
			return result;
		    }
		    {
			const char *fp = sv;
			int fneg = 0;
			double dv;
			if (*fp == '-') {
			    fneg = 1;
			    fp++;
			}
			if (math_lex_plain_float(&fp, &dv) && *fp == '\0') {
			    if (keep)
				mptr->cached_pm = pm;
			    result.type = MN_FLOAT;
			    result.u.d = fneg ? -dv : dv;
			    return result;
			}
		    }
		}
	    }
	    mptr->lval = dupstrpfx(mptr->lval, mptr->lval_len);
	    mptr->lval_len = 0;
	}
	s = mptr->lval;
	/* Only a later use of this operand needs a saved subscript. */
	v = keep ? (Value)zhalloc(sizeof(*v)) : &scratch;
	if (!getvalue(v, &s, 1))
	{
	    if (unset(UNSET))
		zerr("%s: parameter not set", mptr->lval);
	    if (isset(FORCEFLOAT)) {
		result.type = MN_FLOAT;
		result.u.d = 0.0;
		return result;
	    }
	    return zero_mnumber;
	}
	if (keep)
	    mptr->pval = v;
	if (errflag)
	    return zero_mnumber;
    }
    result = getnumvalue(v);
    if (isset(FORCEFLOAT) && result.type == MN_INTEGER) {
	result.type = MN_FLOAT;
	result.u.d = (double)result.u.l;
    }
    return result;
}

static mnumber
mathevall(char *s, enum prec_type prec_tp, char **ep)
{
    int xlastbase, xnoeval, xunary, *xprec;
    char *xptr;
    mnumber xyyval;
    char *xyylval;
    int xyylval_len;
    int xsp;
    struct mathvalue *xstack = 0, nstack[STACKSZ];
    mnumber ret;

    if (mlevel >= MAX_MLEVEL) {
	xyyval.type = MN_INTEGER;
	xyyval.u.l = 0;
	*ep = s;

	zerr("math recursion limit exceeded: %s", *ep);

	return xyyval;
    }
    if (mlevel++) {
	MATH_EVAL_SAVE_FIELDS(SAVE_MATH_FIELD)
    } else {
	xlastbase = xnoeval = xunary = xsp = 0;
	xyyval.type = MN_INTEGER;
	xyyval.u.l = 0;
	xyylval = NULL;
	xyylval_len = 0;
	xptr = NULL;
	xprec = NULL;
    }
    prec = isset(CPRECEDENCES) ? c_prec : z_prec;
    stack = nstack;
    lastbase = -1;
    ptr = s;
    sp = -1;
    unary = 1;
    stack[0].val.type = MN_INTEGER;
    stack[0].val.u.l = 0;
    queue_signals();
    mathparse(prec_tp == MPREC_TOP ? TOPPREC : ARGPREC);
    unqueue_signals();
    /*
     * Internally, we parse the contents of parentheses at top
     * precedence... so we can return a parenthesis here if
     * there are too many at the end.
     */
    if (mtok == M_OUTPAR && !errflag)
	zerr("bad math expression: unexpected ')'");
    *ep = ptr;
    DPUTS(!errflag && sp > 0,
	  "BUG: math: wallabies roaming too freely in outback");

    if (errflag) {
	/*
	 * This used to set the return value to errflag.
	 * I don't understand how that could be useful; the
	 * caller doesn't know that's what's happened and
	 * may not get a value at all.
	 * Worse, we reset errflag in execarith() and setting
	 * this explicitly non-zero means a (( ... )) returns
	 * status 0 if there's an error.  That surely can't
	 * be right.  execarith() now detects an error and returns
	 * status 2.
	 */
	ret.type = MN_INTEGER;
	ret.u.l = 0;
    } else {
	if (stack[0].val.type == MN_UNSET)
	    ret = getmathparam(stack, 0);
	else
	    ret = stack[0].val;
    }

    if (--mlevel) {
	MATH_EVAL_SAVE_FIELDS(RESTORE_MATH_FIELD)
    }
    return lastmathval = ret;
}

#undef MATH_EVAL_SAVE_FIELDS
#undef SAVE_MATH_FIELD
#undef RESTORE_MATH_FIELD

/* Keep locale setup off the integer lexer's hot path. */
#if defined(__GNUC__)
__attribute__((__noinline__))
#endif
static double
math_strtod(char *text, char **end)
{
    double value;
#ifdef USE_LOCALE
    char *prev_locale;
#endif
#ifdef PSH_MATH_LOCALE_OBJECT
    {
	int saved_errno = errno;
	int ordinary_token = ((*text >= '0' && *text <= '9') || *text == '.') &&
	    uselocale((locale_t)0) == LC_GLOBAL_LOCALE;
	if (ordinary_token && !math_c_locale)
	    math_c_locale = newlocale(LC_ALL_MASK, "C", (locale_t)0);
	errno = saved_errno;
	if (ordinary_token && math_c_locale)
	    return strtod_l(text, end, math_c_locale);
    }
#endif
#ifdef USE_LOCALE
    prev_locale = dupstring(setlocale(LC_NUMERIC, NULL));
    setlocale(LC_NUMERIC, "POSIX");
#endif
    value = strtod(text, end);
#ifdef USE_LOCALE
    if (prev_locale) setlocale(LC_NUMERIC, prev_locale);
#endif
    return value;
}

static int
lexconstant(void)
{
    char *nptr;

    nptr = ptr;
    if ((unsigned char)(*nptr - '0') <= 9U) {
	if (*nptr == '0') {
	    unsigned char c1 = (unsigned char)nptr[1];
	    if (c1 != 'x' && c1 != 'X' && c1 != 'b' && c1 != 'B' &&
		c1 != '.' && c1 != 'e' && c1 != 'E' && c1 != '#' &&
		c1 != '_' && (unsigned char)(c1 - '0') > 9U) {
		ptr = nptr + 1;
		if (isset(FORCEFLOAT)) {
		    yyval.type = MN_FLOAT;
		    yyval.u.d = 0.0;
		} else {
		    yyval.u.l = 0;
		}
		return NUM;
	    }
	} else {
	    zulong acc = (zulong)(*nptr - '0');
	    char *p = nptr + 1;
	    int digits = 1;
	    while ((unsigned char)(*p - '0') <= 9U && digits < 18) {
		acc = acc * 10 + (zulong)(*p - '0');
		p++;
		digits++;
	    }
	    if (*p != '.' && *p != 'e' && *p != 'E' && *p != '#' &&
		*p != '_' && (unsigned char)(*p - '0') > 9U) {
		ptr = p;
		if (isset(FORCEFLOAT)) {
		    yyval.type = MN_FLOAT;
		    yyval.u.d = (double)(zlong)acc;
		} else {
		    yyval.u.l = (zlong)acc;
		}
		return NUM;
	    }
	}
    }
    if ((unsigned char)(*nptr - '0') <= 9U || *nptr == '.') {
	const char *fp = nptr;
	double dv;
	if (math_lex_plain_float(&fp, &dv)) {
	    ptr = (char *)fp;
	    yyval.type = MN_FLOAT;
	    yyval.u.d = dv;
	    return NUM;
	}
    }
    if (IS_DASH(*nptr))
	nptr++;

    if (*nptr == '0') {
	int lowchar;
	nptr++;
	lowchar = tolower(*nptr);
	if (lowchar == 'x' || lowchar == 'b') {
	    /* Let zstrtol parse number with base */
	    yyval.u.l = zstrtol_underscore(ptr, &ptr, 0, 1);
	    /* Should we set lastbase here? */
	    lastbase = (lowchar == 'b') ? 2 : 16;
	    if (isset(FORCEFLOAT))
	    {
		yyval.type = MN_FLOAT;
		yyval.u.d = (double)yyval.u.l;
	    }
	    return NUM;
	}
	else if (isset(OCTALZEROES))
	{
	    char *ptr2;

	    /*
	     * Make sure this is a real octal constant;
	     * it can't be a base indication (always decimal)
	     * or a floating point number.
	     */
	    for (ptr2 = nptr; idigit(*ptr2) || *ptr2 == '_'; ptr2++)
		;

	    if (ptr2 > nptr && *ptr2 != '.' && *ptr2 != 'e' &&
		*ptr2 != 'E' && *ptr2 != '#')
	    {
		yyval.u.l = zstrtol_underscore(ptr, &ptr, 0, 1);
		lastbase = 8;
		if (isset(FORCEFLOAT))
		{
		    yyval.type = MN_FLOAT;
		    yyval.u.d = (double)yyval.u.l;
		}
		return NUM;
	    }
	    nptr = ptr2;
	}
    }
    while (idigit(*nptr) || *nptr == '_')
	nptr++;

    if (*nptr == '.' || *nptr == 'e' || *nptr == 'E') {
	char *ptr2;
	/* it's a float */
	yyval.type = MN_FLOAT;
	if (*nptr == '.') {
	    nptr++;
	    while (idigit(*nptr) || *nptr == '_')
		nptr++;
	}
	if (*nptr == 'e' || *nptr == 'E') {
	    nptr++;
	    if (*nptr == '+' || IS_DASH(*nptr))
		nptr++;
	    while (idigit(*nptr) || *nptr == '_')
		nptr++;
	}
	for (ptr2 = ptr; ptr2 < nptr; ptr2++) {
	    if (*ptr2 == '_') {
		int len = nptr - ptr;
		char *readp, *writep;
		ptr = dupstring(ptr);
		/* Compact the numeric span, then move the remaining expression once. */
		for (readp = writep = ptr; len; len--, readp++) {
		    if (*readp != '_')
			*writep++ = *readp;
		}
		memmove(writep, readp, strlen(readp) + 1);
		break;
	    }
	}
	yyval.u.d = math_strtod(ptr, &nptr);
	if (ptr == nptr || *nptr == '.') {
	    zerr("bad floating point constant");
	    return EOI;
	}
	ptr = nptr;
    } else {
	/* it's an integer */
	yyval.u.l = zstrtol_underscore(ptr, &ptr, 10, 1);

	if (*ptr == '#') {
	    ptr++;
	    lastbase = yyval.u.l;
	    yyval.u.l = zstrtol_underscore(ptr, &ptr, lastbase, 1);
	}
	if (isset(FORCEFLOAT))
	{
	    yyval.type = MN_FLOAT;
	    yyval.u.d = (double)yyval.u.l;
	}
    }
    return NUM;
}

/**/
int outputradix;

/**/
int outputunderscore;

#ifndef HAVE_ISINF
/**/
int
isinf(double x)
{
    if ((-1.0 < x) && (x < 1.0))       /* x is small, and thus finite */
       return (0);
    else if ((x + x) == x)             /* only true if x == Infinity */
       return (1);
    else                               /* must be finite (normal or subnormal), or NaN */
       return (0);
}
#endif

#if !defined(HAVE_ISNAN)
static double
store(double *x)
{
    return (*x);
}

/**/
int
isnan(double x)
{
    /* (x != x) should be sufficient, but some compilers incorrectly optimize it away */
    return (store(&x) != store(&x));
}
#endif

/**/
static int
zzlex(void)
{
    int cct = 0;
    char *ie;
    yyval.type = MN_INTEGER;

    for (;; cct = 0)
	switch (*ptr++) {
	case '+':
	    if (*ptr == '+') {
		ptr++;
		return (unary) ? PREPLUS : POSTPLUS;
	    }
	    if (*ptr == '=') {
		ptr++;
		return PLUSEQ;
	    }
	    return (unary) ? UPLUS : PLUS;
	case '-':
	case Dash:
	    if (IS_DASH(*ptr)) {
		ptr++;
		return (unary) ? PREMINUS : POSTMINUS;
	    }
	    if (*ptr == '=') {
		ptr++;
		return MINUSEQ;
	    }
	    if (unary) {
		if (idigit(*ptr) || *ptr == '.') {
		    int ctype = lexconstant();
		    if (ctype == NUM)
		    {
			if (yyval.type == MN_FLOAT)
			{
			    yyval.u.d = -yyval.u.d;
			}
			else
			{
			    yyval.u.l = -yyval.u.l;
			}
		    }
		    return ctype;
		} else
		    return UMINUS;
	    } else
		return MINUS;
	case '(':
	    return M_INPAR;
	case ')':
	    return M_OUTPAR;
	case '!':
	    if (*ptr == '=') {
		ptr++;
		return NEQ;
	    }
	    return NOT;
	case '~':
	    return COMP;
	case '&':
	    if (*ptr == '&') {
		if (*++ptr == '=') {
		    ptr++;
		    return DANDEQ;
		}
		return DAND;
	    } else if (*ptr == '=') {
		ptr++;
		return ANDEQ;
	    }
	    return AND;
	case '|':
	    if (*ptr == '|') {
		if (*++ptr == '=') {
		    ptr++;
		    return DOREQ;
		}
		return DOR;
	    } else if (*ptr == '=') {
		ptr++;
		return OREQ;
	    }
	    return OR;
	case '^':
	    if (*ptr == '^') {
		if (*++ptr == '=') {
		    ptr++;
		    return DXOREQ;
		}
		return DXOR;
	    } else if (*ptr == '=') {
		ptr++;
		return XOREQ;
	    }
	    return XOR;
	case '*':
	    if (*ptr == '*') {
		if (*++ptr == '=') {
		    ptr++;
		    return POWEREQ;
		}
		return POWER;
	    }
	    if (*ptr == '=') {
		ptr++;
		return MULEQ;
	    }
	    return MUL;
	case '/':
	    if (*ptr == '=') {
		ptr++;
		return DIVEQ;
	    }
	    return DIV;
	case '%':
	    if (*ptr == '=') {
		ptr++;
		return MODEQ;
	    }
	    return MOD;
	case '<':
	    if (*ptr == '<') {
		if (*++ptr == '=') {
		    ptr++;
		    return SHLEFTEQ;
		}
		return SHLEFT;
	    } else if (*ptr == '=') {
		ptr++;
		return LEQ;
	    }
	    return LES;
	case '>':
	    if (*ptr == '>') {
		if (*++ptr == '=') {
		    ptr++;
		    return SHRIGHTEQ;
		}
		return SHRIGHT;
	    } else if (*ptr == '=') {
		ptr++;
		return GEQ;
	    }
	    return GRE;
	case '=':
	    if (*ptr == '=') {
		ptr++;
		return DEQ;
	    }
	    return EQ;
	case '$':
	    yyval.u.l = mypid;
	    return NUM;
	case '?':
	    if (unary) {
		yyval.u.l = lastval;
		return NUM;
	    }
	    return QUEST;
	case ':':
	    return COLON;
	case ',':
	    return COMMA;
	case '\0':
	    ptr--;
	    return EOI;
	case '[':
	    {
		int n, checkradix = 0;

		if (idigit(*ptr)) {
		    n = zstrtol(ptr, &ptr, 10);
		    if (*ptr != ']' || !idigit(*++ptr)) {
			zerr("bad base syntax");
			return EOI;
		    }
		    yyval.u.l = zstrtol(ptr, &ptr, lastbase = n);
		    return NUM;
		}
		if (*ptr == '#') {
		    n = 1;
		    if (*++ptr == '#') {
			n = -1;
			ptr++;
		    }
		    if (!idigit(*ptr) && *ptr != '_')
			goto bofs;
		    if (idigit(*ptr)) {
			outputradix = n * zstrtol(ptr, &ptr, 10);
			checkradix = 1;
		    }
		    if (*ptr == '_') {
			ptr++;
			if (idigit(*ptr))
			    outputunderscore = zstrtol(ptr, &ptr, 10);
			else
			    outputunderscore = 3;
		    }
		} else {
		    bofs:
		    zerr("bad output format specification");
		    return EOI;
		}
		if(*ptr != ']')
			goto bofs;
		if (checkradix) {
		    n = (outputradix < 0) ? -outputradix : outputradix;
		    if (n < 2 || n > 36) {
			zerr("invalid base (must be 2 to 36 inclusive): %d",
			     outputradix);
			return EOI;
		    }
		}
		ptr++;
		break;
	    }
	case ' ': /* Fall through! */
	case '\t':
	case '\n':
	case '"': /* POSIX says ignore these */
	case Dnull:
	    break;
	default:
	    if (idigit(*--ptr) || *ptr == '.')
		return lexconstant();
	    if (*ptr == '#') {
		if (*++ptr == '\\' || *ptr == '#') {
		    int v;
		    char *optr = ptr;

		    ptr++;
		    if (!*ptr) {
			zerr("bad math expression: character missing after ##");
			return EOI;
		    }
		    if(!(ptr = getkeystring(ptr, NULL, GETKEYS_MATH, &v))) {
			zerr("bad math expression: bad character after ##");
			ptr = optr;
			return EOI;
		    }
		    yyval.u.l = v;
		    return NUM;
		}
		cct = 1;
	    }
	    {
		char *p = ptr;
		int ascii_only = 1;

		while (typtab[(unsigned char)*ptr] & IIDENT)
		    ptr++;
		if ((unsigned char)*ptr > 0x7f) {
		    ie = itype_end(ptr, IIDENT, 0);
		    if (ie != ptr) {
			ptr = ie;
			ascii_only = 0;
		    }
		}
		if (ptr != p) {
		    int func = 0;

		    if (ptr - p == 3 && !EMULATION(EMULATE_SH)) {
			if ((p[0] == 'N' || p[0] == 'n') &&
			    (p[1] == 'A' || p[1] == 'a') &&
			    (p[2] == 'N' || p[2] == 'n')) {
			    yyval.type = MN_FLOAT;
			    yyval.u.d = 0.0;
			    yyval.u.d /= yyval.u.d;
			    return NUM;
			}
			else if ((p[0] == 'I' || p[0] == 'i') &&
				 (p[1] == 'N' || p[1] == 'n') &&
				 (p[2] == 'F' || p[2] == 'f')) {
			    yyval.type = MN_FLOAT;
			    yyval.u.d = 0.0;
			    yyval.u.d = 1.0 / yyval.u.d;
			    return NUM;
			}
		    }
		    if (*ptr == '[' || (!cct && *ptr == '(')) {
			char op = *ptr, cp = ((*ptr == '[') ? ']' : ')');
			int l;
			func = (op == '(');
			for (ptr++, l = 1; *ptr && l; ptr++) {
			    if (*ptr == op)
				l++;
			    if (*ptr == cp)
				l--;
			    if (*ptr == '\\' && ptr[1])
				ptr++;
			}
			yylval = dupstrpfx(p, ptr - p);
			yylval_len = 0;
			return (func ? FUNC : (cct ? CID : ID));
		    }
		    if (!cct && ascii_only && (size_t)(ptr - p) < 64) {
			yylval = p;
			yylval_len = (int)(ptr - p);
			return ID;
		    }
		    yylval = dupstrpfx(p, ptr - p);
		    yylval_len = 0;
		    return (cct ? CID : ID);
		}
	    }
	    if (cct) {
		yyval.u.l = poundgetfn(NULL);
		return NUM;
	    }
	    return EOI;
	}
}

/**/
static void
push(mnumber val, char *lval, int lval_len, int getme)
{
    if (sp == STACKSZ - 1)
	zerr("stack overflow");
    else
	sp++;
    stack[sp].val = val;
    stack[sp].lval = lval;
    stack[sp].lval_len = lval_len;
    stack[sp].pval = NULL;
    stack[sp].cached_pm = NULL;
    if (getme)
	stack[sp].val.type = MN_UNSET;
}

/**/
static inline mnumber
pop(int noget, int keep)
{
    struct mathvalue *mv = stack+sp;

    if (mv->val.type == MN_UNSET && !noget)
	mv->val = getmathparam(mv, keep);
    sp--;
    return errflag ? zero_mnumber : mv->val;
}

/**/
static mnumber
getcvar(char *s)
{
    char *t;
    mnumber mn;
    mn.type = MN_INTEGER;

    queue_signals();
    if (!(t = getsparam(s)))
	mn.u.l = 0;
    else {
#ifdef MULTIBYTE_SUPPORT
	if (isset(MULTIBYTE)) {
	    wint_t wc;
	    (void)mb_metacharlenconv(t, &wc);
	    if (wc != WEOF) {
		mn.u.l = (zlong)wc;
		unqueue_signals();
		return mn;
	    }
	}
#endif
	mn.u.l = (unsigned char) (*t == Meta ? t[1] ^ 32 : *t);
    }
    unqueue_signals();
    return mn;
}

/**/
static mnumber
setmathvar(struct mathvalue *mvp, mnumber v)
{
    Param pm;

    if (mvp->pval) {
	/*
	 * This value may have been hanging around for a while.
	 * Be ultra-paranoid in checking the variable is still valid.
	 */
	char *s = mvp->lval, *ptr;
	Param pm;
	DPUTS(!mvp->lval, "no variable name but variable value in math");
	if ((ptr = strchr(s, '[')))
	    s = dupstrpfx(s, ptr - s);
	pm = (Param) paramtab->getnode(paramtab, s);
	if (pm == mvp->pval->pm) {
	    if (noeval)
		return v;
	    setnumvalue(mvp->pval, v);
	    return v;
	}
	/* Different parameter, start again from scratch */
	mvp->pval = NULL;
    }
    if (!mvp->lval) {
	zerr("bad math expression: lvalue required");
	v.type = MN_INTEGER;
	v.u.l = 0;
	return v;
    }
    if (noeval)
	return v;
    if (mvp->lval_len > 0) {
	char name[64];
	int same_pm;
	memcpy(name, mvp->lval, (size_t)mvp->lval_len);
	name[mvp->lval_len] = '\0';
	pm = (Param) paramtab->getnode(paramtab, name);
	same_pm = (mvp->cached_pm != NULL && pm == mvp->cached_pm);
	if (pm && isset(EXECOPT) && !isset(ALLEXPORT) && !pm->env &&
	    !(pm->node.flags & (PM_UNSET|PM_READONLY|PM_RESTRICTED|PM_EXPORTED)) &&
	    (same_pm || !isset(WARNNESTEDVAR) || pm->level >= locallevel)) {
	    int pmt = PM_TYPE(pm->node.flags);
	    if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu) {
		zlong iv = (v.type == MN_INTEGER) ? v.u.l : (zlong)v.u.d;
		pm->u.val = iv;
		if (!same_pm) {
		    pm->node.flags &= ~PM_DEFAULTED;
		    if (v.type != MN_INTEGER) {
			v.u.l = iv;
			v.type = MN_INTEGER;
		    }
		}
		if (!pm->base && lastbase != -1)
		    pm->base = lastbase;
		return v;
	    }
	    if ((pmt == PM_FFLOAT || pmt == PM_EFLOAT) &&
		pm->gsu.f == &stdfloat_gsu) {
		double dv = (v.type == MN_FLOAT) ? v.u.d : (double)v.u.l;
		pm->u.dval = dv;
		if (!same_pm) {
		    pm->node.flags &= ~PM_DEFAULTED;
		    if (v.type != MN_FLOAT) {
			v.u.d = dv;
			v.type = MN_FLOAT;
		    }
		}
		return v;
	    }
	}
	if (same_pm) {
	    struct value sv;
	    memset(&sv, 0, sizeof(sv));
	    sv.pm = pm;
	    sv.end = -1;
	    setnumvalue(&sv, v);
	    return v;
	}
	mvp->cached_pm = NULL;
	mvp->lval = dupstrpfx(mvp->lval, mvp->lval_len);
	mvp->lval_len = 0;
    }
    untokenize(mvp->lval);
    pm = setnparam(mvp->lval, v);
    if (pm) {
	/*
	 * If we are performing an assignment, we return the
	 * number with the same type as the parameter we are
	 * assigning to, in the spirit of the way assignments
	 * in C work.  Note this was a change to long-standing
	 * zsh behaviour.
	 */
	switch (PM_TYPE(pm->node.flags)) {
	case PM_INTEGER:
	    if (v.type != MN_INTEGER) {
		v.u.l = (zlong)v.u.d;
		v.type = MN_INTEGER;
	    }
	    break;

	case PM_EFLOAT:
	case PM_FFLOAT:
	    if (v.type != MN_FLOAT) {
		v.u.d = (double)v.u.l;
		v.type = MN_FLOAT;
	    }
	    break;
	}
    }
    return v;
}


/**/
static mnumber
callmathfunc(char *o)
{
    MathFunc f;
    char *a, *n;
    char sbuf[128];
    size_t olen = strlen(o);
    static mnumber dummy;

    if (olen < sizeof(sbuf)) {
	memcpy(sbuf, o, olen + 1);
	n = a = sbuf;
    } else {
	n = a = dupstring(o);
    }

    while (*a != '(')
	a++;
    *a++ = '\0';
    if (n == sbuf)
	sbuf[olen - 1] = '\0';
    else
	a[strlen(a) - 1] = '\0';

    if ((f = getmathfunc(n, 1))) {
	if ((f->flags & (MFF_STR|MFF_USERFUNC)) == MFF_STR) {
	    if (n == sbuf) {
		n = dupstring(n);
		a = dupstring(a);
	    }
	    return f->sfunc(n, a, f->funcid);
	} else if (!(f->flags & MFF_USERFUNC)) {
	    int argc = 0;
	    mnumber sargv[4];
	    LinkList l = NULL;
	    unsigned used = 0;

	    while (iblank(*a))
		a++;
	    if (*a && mbc_eval(a, 1, &sargv[0], &used) && a[used] == '\0') {
		argc = 1;
		a += used;
	    } else {
		while (*a) {
		    mnumber marg = mathevall(a, MPREC_ARG, &a);
		    if (argc < 4) {
			sargv[argc] = marg;
		    } else {
			mnumber *q;
			if (!l) {
			    int j;
			    l = newlinklist();
			    for (j = 0; j < 4; j++) {
				q = (mnumber *) zhalloc(sizeof(mnumber));
				*q = sargv[j];
				addlinknode(l, q);
			    }
			}
			q = (mnumber *) zhalloc(sizeof(mnumber));
			*q = marg;
			addlinknode(l, q);
		    }
		    argc++;
		    if (errflag || mtok != COMMA)
			break;
		}
	    }
	    if (*a && !errflag)
		zerr("bad math expression: illegal character: %c", *a);
	    if (!errflag) {
		if (argc >= f->minargs && (f->maxargs < 0 ||
					   argc <= f->maxargs)) {
		    mnumber *argv = NULL;
		    if (l) {
			LinkNode node;
			mnumber *q = argv =
			    (mnumber *)zhalloc(argc * sizeof(mnumber));
			for (node = firstnode(l); node; incnode(node))
			    *q++ = *(mnumber *)getdata(node);
		    } else if (argc) {
			argv = sargv;
		    }
		    return f->nfunc(n, argc, argv, f->funcid);
		} else
		    zerr("wrong number of arguments: %s", o);
	    }
	} else {
	    int argc = 0;
	    mnumber marg;
	    LinkList l = newlinklist();

	    if (n == sbuf)
		n = dupstring(n);
	    /* first argument is function name: always use mathfunc */
	    addlinknode(l, n);

	    if (f->flags & MFF_STR) {
		if (!*a) {
		    addlinknode(l, dupstring(""));
		    argc++;
		}
	    } else {
		while (iblank(*a))
		    a++;
	    }
	    while (*a) {
		if (*a) {
		    char *str;
		    argc++;
		    if (f->flags & MFF_STR) {
			str = dupstring(a);
			a = "";
		    } else {
			marg = mathevall(a, MPREC_ARG, &a);
			if (marg.type & MN_FLOAT) {
			    /* convfloat is off the heap */
			    str = convfloat(marg.u.d, 0, 0, NULL);
			} else {
			    char buf[BDIGBUFSIZE];
			    convbase(buf, marg.u.l, 10);
			    str = dupstring(buf);
			}
		    }
		    addlinknode(l, str);
		    if (errflag || mtok != COMMA)
			break;
		}
	    }
	    if (*a && !errflag)
		zerr("bad math expression: illegal character: %c", *a);
	    if (!errflag) {
		if (argc >= f->minargs && (f->maxargs < 0 ||
					   argc <= f->maxargs)) {
		    char *shfnam = f->module ? f->module : n;
		    Shfunc shfunc = getshfunc(shfnam);
		    if (!shfunc)
			zerr("no such function: %s", shfnam);
		    else {
			doshfunc(shfunc, l, 1);
			return lastmathval;
		    }
		} else
		    zerr("wrong number of arguments: %s", o);
	    }
	}
    } else {
	zerr("unknown function: %s", n);
    }

    dummy.type = MN_INTEGER;
    dummy.u.l = 0;

    return dummy;
}

/**/
static int
notzero(mnumber a)
{
    if ((a.type & MN_INTEGER) && a.u.l == 0) {
        zerr("division by zero");
        return 0;
    }
    return 1;
}

/* macro to pop three values off the value stack */

static void
op(int what)
{
    mnumber a, b, c, *spval;
    int tp = type[what];

    if (errflag)
	return;
    if (sp < 0) {
	zerr("bad math expression: stack empty");
	return;
    }

    if (tp & (OP_A2|OP_A2IR|OP_A2IO|OP_E2|OP_E2IO)) {
	/* Make sure anyone seeing this message reports it. */
	DPUTS(sp < 1, "BUG: math: not enough wallabies in outback.");
	b = pop(0, 0);
	a = pop(what == EQ, tp & (OP_E2|OP_E2IO));
	if (errflag)
	    return;

	if (tp & (OP_A2IO|OP_E2IO)) {
	    /* coerce to integers */
	    if (a.type & MN_FLOAT) {
		a.type = MN_INTEGER;
		a.u.l = (zlong)a.u.d;
	    }
	    if (b.type & MN_FLOAT) {
		b.type = MN_INTEGER;
		b.u.l = (zlong)b.u.d;
	    }
	} else if (a.type != b.type && what != COMMA &&
		   (a.type != MN_UNSET || what != EQ)) {
	    /*
	     * Different types, so coerce to float.
	     * It may happen during an assignment that the LHS
	     * variable is actually an integer, but there's still
	     * no harm in doing the arithmetic in floating point;
	     * the assignment will do the correct conversion.
	     * This way, if the parameter is actually a scalar, but
	     * used to contain an integer, we can write a float into it.
	     */
	    if (a.type & MN_INTEGER) {
		a.type = MN_FLOAT;
		a.u.d = (double)a.u.l;
	    }
	    if (b.type & MN_INTEGER) {
		b.type = MN_FLOAT;
		b.u.d = (double)b.u.l;
	    }
	}

	if (noeval) {
	    c.type = MN_INTEGER;
	    c.u.l = 0;
	} else {
	    /*
	     * type for operation: usually same as operands, but e.g.
	     * (a == b) returns int.
	     */
	    c.type = (tp & OP_A2IR) ? MN_INTEGER : a.type;

	    switch(what) {
	    case AND:
	    case ANDEQ:
		c.u.l = a.u.l & b.u.l;
		break;
	    case XOR:
	    case XOREQ:
		c.u.l = a.u.l ^ b.u.l;
		break;
	    case OR:
	    case OREQ:
		c.u.l = a.u.l | b.u.l;
		break;
	    case MUL:
	    case MULEQ:
		if (c.type == MN_FLOAT)
		    c.u.d = a.u.d * b.u.d;
		else
		    c.u.l = a.u.l * b.u.l;
		break;
	    case DIV:
	    case DIVEQ:
		if (!notzero(b))
		    return;
		if (c.type == MN_FLOAT)
		    c.u.d = a.u.d / b.u.d;
		else {
		    /*
		     * Avoid exception when dividing the smallest
		     * negative integer by -1.  Always treat it the
		     * same as multiplication.  This still doesn't give
		     * numerically the right answer in two's complement,
		     * but treating both these in the same way seems
		     * reasonable.
		     */
		    if (b.u.l == -1)
			c.u.l = - a.u.l;
		    else
			c.u.l = a.u.l / b.u.l;
		}
		break;
	    case MOD:
	    case MODEQ:
		if (!notzero(b))
		    return;
		/*
		 * Avoid exception as above.
		 * Any integer mod -1 is the same as any integer mod 1
		 * i.e. zero.
		 */
		if (c.type == MN_FLOAT)
		    c.u.d = psh_fmod(a.u.d, b.u.d);
		else if (b.u.l == -1)
		    c.u.l = 0;
		else
		    c.u.l = a.u.l % b.u.l;
		break;
	    case PLUS:
	    case PLUSEQ:
		if (c.type == MN_FLOAT)
		    c.u.d = a.u.d + b.u.d;
		else
		    c.u.l = a.u.l + b.u.l;
		break;
	    case MINUS:
	    case MINUSEQ:
		if (c.type == MN_FLOAT)
		    c.u.d = a.u.d - b.u.d;
		else
		    c.u.l = a.u.l - b.u.l;
		break;
	    case SHLEFT:
	    case SHLEFTEQ:
		c.u.l = a.u.l << b.u.l;
		break;
	    case SHRIGHT:
	    case SHRIGHTEQ:
		c.u.l = a.u.l >> b.u.l;
		break;
	    case LES:
		c.u.l = (zlong)
		    (a.type == MN_FLOAT ? (a.u.d < b.u.d) : (a.u.l < b.u.l));
		break;
	    case LEQ:
		c.u.l = (zlong)
		    (a.type == MN_FLOAT ? (a.u.d <= b.u.d) : (a.u.l <= b.u.l));
		break;
	    case GRE:
		c.u.l = (zlong)
		    (a.type == MN_FLOAT ? (a.u.d > b.u.d) : (a.u.l > b.u.l));
		break;
	    case GEQ:
		c.u.l = (zlong)
		    (a.type == MN_FLOAT ? (a.u.d >= b.u.d) : (a.u.l >= b.u.l));
		break;
	    case DEQ:
		c.u.l = (zlong)
		    (a.type == MN_FLOAT ? (a.u.d == b.u.d) : (a.u.l == b.u.l));
		break;
	    case NEQ:
		c.u.l = (zlong)
		    (a.type == MN_FLOAT ? (a.u.d != b.u.d) : (a.u.l != b.u.l));
		break;
	    case DAND:
	    case DANDEQ:
		c.u.l = (zlong)(a.u.l && b.u.l);
		break;
	    case DOR:
	    case DOREQ:
		c.u.l = (zlong)(a.u.l || b.u.l);
		break;
	    case DXOR:
	    case DXOREQ:
		c.u.l = (zlong)((a.u.l && !b.u.l) || (!a.u.l && b.u.l));
		break;
	    case COMMA:
		c = b;
		break;
	    case POWER:
	    case POWEREQ:
		if (c.type == MN_INTEGER && b.u.l < 0) {
		    /* produces a real result, so cast to real. */
		    a.type = b.type = c.type = MN_FLOAT;
		    a.u.d = (double) a.u.l;
		    b.u.d = (double) b.u.l;
		}
		if (c.type == MN_INTEGER) {
		    for (c.u.l = 1; b.u.l--; c.u.l *= a.u.l);
		} else {
		    if (b.u.d <= 0 && !notzero(a))
			return;
		    if (a.u.d < 0) {
			/* Error if (-num ** b) and b is not an integer */
			double tst = (double)(zlong)b.u.d;
			if (tst != b.u.d) {
			    zerr("bad math expression: imaginary power");
			    return;
			}
		    }
		    c.u.d = psh_pow(a.u.d, b.u.d);
		}
		break;
	    case EQ:
		c = b;
		break;
	    }
	}
	if (tp & (OP_E2|OP_E2IO)) {
	    struct mathvalue *mvp = stack + sp + 1;
	    c = setmathvar(mvp, c);
	    push(c, mvp->lval, mvp->lval_len, 0);
	} else
	    push(c, NULL, 0, 0);
	return;
    }

    spval = &stack[sp].val;
    if (stack[sp].val.type == MN_UNSET) {
	*spval = getmathparam(stack + sp, 1);
	if (errflag)
	    return;
    }
    switch (what) {
    case NOT:
	if (spval->type & MN_FLOAT) {
	    spval->u.l = !spval->u.d;
	    spval->type = MN_INTEGER;
	} else
	    spval->u.l = !spval->u.l;
	break;
    case COMP:
	if (spval->type & MN_FLOAT) {
	    spval->u.l = ~((zlong)spval->u.d);
	    spval->type = MN_INTEGER;
	} else
	    spval->u.l = ~spval->u.l;
	break;
    case POSTPLUS:
	a = *spval;
	if (spval->type & MN_FLOAT)
	    a.u.d++;
	else
	    a.u.l++;
	(void)setmathvar(stack + sp, a);
	break;
    case POSTMINUS:
	a = *spval;
	if (spval->type & MN_FLOAT)
	    a.u.d--;
	else
	    a.u.l--;
	(void)setmathvar(stack + sp, a);
	break;
    case UPLUS:
	break;
    case UMINUS:
	if (spval->type & MN_FLOAT)
	    spval->u.d = -spval->u.d;
	else
	    spval->u.l = -spval->u.l;
	break;
    case QUEST:
	DPUTS(sp < 2, "BUG: math: three shall be the number of the counting.");
	c = pop(0, 0);
	b = pop(0, 0);
	a = pop(0, 0);
	if (errflag)
	    return;
	/* b and c can stay different types in this case. */
	push(((a.type & MN_FLOAT) ? a.u.d : a.u.l) ? b : c, NULL, 0, 0);
	break;
    case COLON:
	zerr("bad math expression: ':' without '?'");
	break;
    case PREPLUS:
	if (spval->type & MN_FLOAT)
	    spval->u.d++;
	else
	    spval->u.l++;
	setmathvar(stack + sp, *spval);
	break;
    case PREMINUS:
	if (spval->type & MN_FLOAT)
	    spval->u.d--;
	else
	    spval->u.l--;
	setmathvar(stack + sp, *spval);
	break;
    default:
	zerr("bad math expression: out of integers");
	return;
    }
    stack[sp].lval = NULL;
    stack[sp].lval_len = 0;
    stack[sp].pval = NULL;
    stack[sp].cached_pm = NULL;
}


/**/
static void
bop(int tk)
{
    mnumber *spval = &stack[sp].val;
    int tst;

    if (stack[sp].val.type == MN_UNSET)
	*spval = getmathparam(stack + sp, 1);
    tst = (spval->type & MN_FLOAT) ? (zlong)spval->u.d : spval->u.l; 

    switch (tk) {
    case DAND:
    case DANDEQ:
	if (!tst)
	    noeval++;
	break;
    case DOR:
    case DOREQ:
	if (tst)
	    noeval++;
	break;
    };
}


/**/
mnumber
matheval_cached(char *s, Wordcode site)
{
    char *junk;
    mnumber x;
    int xmtok = mtok;
    if (!mlevel)
	outputradix = outputunderscore = 0;

    if (*s == Nularg)
	s++;
    if (!*s) {
	x.type = MN_INTEGER;
	x.u.l = 0;
	return x;
    }
    if (mbc_eval_with_site(s, 0, site, &x, NULL))
	return lastmathval = x;
    x = mathevall(s, MPREC_TOP, &junk);
    mtok = xmtok;
    if (*junk)
	zerr("bad math expression: illegal character: %c", *junk);
    return x;
}

/**/
zlong
mathevali_cached(char *s, Wordcode site)
{
    mnumber x = matheval_cached(s, site);
    return (x.type & MN_FLOAT) ? (zlong)x.u.d : x.u.l;
}

/**/
mod_export mnumber
matheval(char *s)
{
    char *junk;
    mnumber x;
    int xmtok = mtok;
    /* maintain outputradix and outputunderscore across levels of evaluation */
    if (!mlevel)
	outputradix = outputunderscore = 0;

    if (*s == Nularg)
	s++;
    if (!*s) {
	x.type = MN_INTEGER;
	x.u.l = 0;
	return x;
    }
    if (mbc_eval(s, 0, &x, NULL))
	return lastmathval = x;
    x = mathevall(s, MPREC_TOP, &junk);
    mtok = xmtok;
    if (*junk)
	zerr("bad math expression: illegal character: %c", *junk);
    return x;
}

/**/
mod_export zlong
mathevali(char *s)
{
    mnumber x = matheval(s);
    return (x.type & MN_FLOAT) ? (zlong)x.u.d : x.u.l;
}


/**/
zlong
mathevalarg(char *s, char **ss)
{
    mnumber x;
    int xmtok = mtok;
    unsigned len;

    /*
     * At this entry point we don't allow an empty expression,
     * whereas we do with matheval().  I'm not sure if this
     * difference is deliberate, but it does mean that e.g.
     * $array[$ind] where ind hasn't been set produces an error,
     * which is probably safe.
     *
     * To avoid a more opaque error further in, bail out here.
     */
    if (*s == Nularg)
	s++;
    if (!*s) {
	zerr("bad math expression: empty string");
	return (zlong)0;
    }
    if (!errflag && !noeval && mlevel < MAX_MLEVEL &&
	isset(EXECOPT) && !isset(FORCEFLOAT) && !isset(OCTALZEROES)) {
	const char *p = s;
	zlong val;
	if ((unsigned char)(*p - '0') <= 9U || IS_DASH(*p)) {
	    int neg = 0;
	    if (IS_DASH(*p)) {
		neg = 1;
		p++;
	    }
	    if (mbc_lex_decimal(&p, &val) && *p == '\0') {
		if (neg)
		    val = -val;
		if (!mlevel)
		    lastbase = -1;
		lastmathval.type = MN_INTEGER;
		lastmathval.u.l = val;
		*ss = (char *)p;
		return val;
	    }
	} else if ((unsigned char)*p <= 0x7f &&
		   (typtab[(unsigned char)*p] & IIDENT) &&
		   (paramtab == realparamtab &&
		    paramtab->getnode == psh_std_getparamnode &&
		    paramtab->hash == hasher &&
		    paramtab->cmpnodes == strcmp)) {
	    unsigned hv = 0;
	    while ((unsigned char)*p <= 0x7f &&
		   (typtab[(unsigned char)*p] & IIDENT)) {
		hv += (hv << 5) + (unsigned char)*p;
		p++;
	    }
	    if (*p == '\0') {
		size_t nlen = (size_t)(p - s);
		if (nlen < 32 &&
		    !(nlen == 3 &&
		      ((((s[0] | 32) == 'n') && ((s[1] | 32) == 'a') &&
			((s[2] | 32) == 'n')) ||
		       (((s[0] | 32) == 'i') && ((s[1] | 32) == 'n') &&
			((s[2] | 32) == 'f'))))) {
		    Param pm;
		    queue_signals();
		    pm = mbc_lookup_param(s, hv);
		    if (pm && !(pm->node.flags & (PM_UNSET|PM_AUTOLOAD))) {
			int pmt = PM_TYPE(pm->node.flags);
			if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu) {
			    val = pm->u.val;
			    unqueue_signals();
			    if (!mlevel)
				lastbase = -1;
			    lastmathval.type = MN_INTEGER;
			    lastmathval.u.l = val;
			    *ss = (char *)p;
			    return val;
			}
			if (pmt == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
			    const char *sv = pm->u.str;
			    if (!sv || !*sv) {
				unqueue_signals();
				if (!mlevel)
				    lastbase = -1;
				lastmathval.type = MN_INTEGER;
				lastmathval.u.l = 0;
				*ss = (char *)p;
				return 0;
			    }
			    if (math_parse_plain_decimal(sv, &val)) {
				unqueue_signals();
				if (!mlevel)
				    lastbase = -1;
				lastmathval.type = MN_INTEGER;
				lastmathval.u.l = val;
				*ss = (char *)p;
				return val;
			    }
			}
		    }
		    unqueue_signals();
		}
		goto slow_arg;
	    }
	}
    }
    if (mbc_eval(s, 1, &x, &len)) {
	*ss = s + len;
	lastmathval = x;
	return x.u.l;
    }
slow_arg:
    x = mathevall(s, MPREC_ARG, ss);
    if (mtok == COMMA)
	(*ss)--;
    mtok = xmtok;
    return (x.type & MN_FLOAT) ? (zlong)x.u.d : x.u.l;
}

/*
 * Make sure we have an operator or an operand, whatever is expected.
 * For this purpose, unary operators constitute part of an operand.
 */

/**/
static inline void
checkunary(int mtokc, char *mptr)
{
    int errmsg = 0;
    int tp = type[mtokc];
    if (tp & (OP_A2|OP_A2IR|OP_A2IO|OP_E2|OP_E2IO|OP_OP)) {
	if (unary)
	    errmsg = 1;
    } else {
	if (!unary)
	    errmsg = 2;
    }
    if (errmsg) {
	int len, over = 0;
	char *errtype = errmsg == 2 ? "operator" : "operand";
	while (inblank(*mptr))
	    mptr++;
	len = ztrlen(mptr);
	if (len > 10) {
	    len = 10;
	    over = 1;
	}
	if (!*mptr)
	    zerr("bad math expression: %s expected at end of string",
		errtype);
	else
	    zerr("bad math expression: %s expected at `%l%s'",
		 errtype, mptr, len, over ? "..." : "");
    }
    unary = !(tp & OP_OPF);
}

/* operator-precedence parse the string and execute */

/**/
static void
mathparse(int pc)
{
    zlong q;
    int otok, onoeval;
    int cur_pc = pc;
    int op_tok[64], op_pc[64];
    int osp = 0;
    char *optr = ptr;

    if (errflag)
	return;
    mtok = zzlex();
    /* Handle empty input */
    if (pc == TOPPREC && mtok == EOI)
	return;
    checkunary(mtok, optr);
    for (;;) {
	while (prec[mtok] <= cur_pc) {
	    if (errflag)
		return;
	    switch (mtok) {
	    case NUM:
		push(yyval, NULL, 0, 0);
		break;
	    case ID:
		push(zero_mnumber, yylval, yylval_len, !noeval);
		break;
	    case CID:
		push((noeval ? zero_mnumber : getcvar(yylval)), yylval, 0, 0);
		break;
	    case FUNC:
		push((noeval ? zero_mnumber : callmathfunc(yylval)), yylval, 0, 0);
		break;
	    case M_INPAR:
		mathparse(TOPPREC);
		if (mtok != M_OUTPAR) {
		    if (!errflag)
			zerr("bad math expression: ')' expected");
		    return;
		}
		break;
	    case QUEST:
		if (stack[sp].val.type == MN_UNSET)
		    stack[sp].val = getmathparam(stack + sp, 1);
		q = (stack[sp].val.type == MN_FLOAT) ?
		    (stack[sp].val.u.d == 0 ? 0 : 1) :
		    stack[sp].val.u.l;

		if (!q)
		    noeval++;
		mathparse(prec[COLON] - 1);
		if (!q)
		    noeval--;
		if (mtok != COLON) {
		    if (!errflag)
			zerr("bad math expression: ':' expected");
		    return;
		}
		if (q)
		    noeval++;
		mathparse(prec[QUEST]);
		if (q)
		    noeval--;
		op(QUEST);
		continue;
	    default:
		otok = mtok;
		if (MTYPE(type[otok]) == BOOL || osp == 64) {
		    onoeval = noeval;
		    if (MTYPE(type[otok]) == BOOL)
			bop(otok);
		    mathparse(prec[otok] - (MTYPE(type[otok]) != RL));
		    noeval = onoeval;
		    op(otok);
		    continue;
		}
		op_tok[osp] = otok;
		op_pc[osp] = cur_pc;
		osp++;
		cur_pc = prec[otok] - (MTYPE(type[otok]) != RL);
		optr = ptr;
		mtok = zzlex();
		checkunary(mtok, optr);
		continue;
	    }
	    optr = ptr;
	    mtok = zzlex();
	    checkunary(mtok, optr);
	}
	if (!osp)
	    break;
	osp--;
	cur_pc = op_pc[osp];
	op(op_tok[osp]);
	if (errflag)
	    return;
    }
}

/* =========================================================================
 * Phase E: Hot-Loop Super-Bytecode Compiler & Register-Unboxed VM
 *
 * Compiles permanent `for ((...))` and `while/until ((...))` loops whose
 * bodies consist of pure integer arithmetic, `if`/`elif`/`else`, `&&`/`||`,
 * nested `for`/`while`, `break`/`continue`, and `:`/`true`/`false` into a
 * single flat bytecode program operating on unboxed `zlong regs[16]`.
 * Any unsupported construct caches LVM_UNSUP and falls back to Zsh's
 * standard loop interpreter with zero semantic drift.
 * ========================================================================= */

#define PSH_LVM_SLOTS      32
#define PSH_LVM_MAX_OPS    250
#define PSH_LVM_MAX_VARS   16
#define PSH_LVM_MAX_CONSTS 30
#define PSH_LVM_MAX_VARBUF 240
#define PSH_LVM_MAX_DEPTH  8
#define PSH_LVM_MAX_PATCH  32

struct psh_lvm_entry {
    Wordcode site;
    unsigned long eprog_gen;
    unsigned long cmdtab_gen;
    struct mbc_hdr h;
    char var_buf[PSH_LVM_MAX_VARBUF];
    unsigned char var_off[PSH_LVM_MAX_VARS];
    unsigned var_hash[PSH_LVM_MAX_VARS];
    union mbc_const consts[PSH_LVM_MAX_CONSTS];
    unsigned short ops[PSH_LVM_MAX_OPS + 1];
    psh_jit_lvm_int_fn jit_int_fn;
    psh_jit_lvm_mixed_fn jit_mixed_fn;
    uint64_t jit_vkind_sig;
    unsigned char jit_int_state;
    unsigned char jit_mixed_state;
};

static struct psh_lvm_entry *psh_lvm_cache;

struct psh_lvm_loop_frame {
    int break_patches[PSH_LVM_MAX_PATCH];
    int n_breaks;
    int cont_patches[PSH_LVM_MAX_PATCH];
    int n_conts;
};

struct psh_lvm_builder {
    struct mbc_view vw;
    const int *ptab;
    unsigned char var_used;
    int depth;
    struct psh_lvm_loop_frame frames[PSH_LVM_MAX_DEPTH];
    int failed;
};

static inline const char *
psh_lvm_decode_str(const char *strs, wordcode wc, char sbuf[4])
{
    if (wc == 6 || wc == 7)
	return "";
    if (wc & 2) {
	sbuf[0] = (char)((wc >> 3) & 0xff);
	sbuf[1] = (char)((wc >> 11) & 0xff);
	sbuf[2] = (char)((wc >> 19) & 0xff);
	sbuf[3] = '\0';
	return sbuf;
    }
    return strs + (wc >> 2);
}

static int
psh_lvm_emit(struct psh_lvm_builder *b, unsigned op_code, unsigned arg)
{
    if (b->failed || b->vw.h->nops >= b->vw.max_ops) {
	b->failed = 1;
	return -1;
    }
    b->vw.ops[b->vw.h->nops] = MBC_OP(op_code, arg);
    return (int)(b->vw.h->nops++);
}

static void
psh_lvm_patch(struct psh_lvm_builder *b, int idx, int target)
{
    if (idx < 0 || target < 0 || target >= PSH_LVM_MAX_OPS) {
	b->failed = 1;
	return;
    }
    b->vw.ops[idx] = (unsigned short)((b->vw.ops[idx] & 0xff00U) |
				      ((unsigned)target & 0xffU));
}

static int
psh_lvm_compile_expr(struct psh_lvm_builder *b, const char *expr)
{
    struct mbc_compile_ctx ctx;
    const char *q;
    unsigned start_op;

    if (b->failed || !expr)
	return 0;
    if (!mbc_table_ready)
	mbc_init_table();
    for (q = expr; *q; q++) {
	if (mbc_bad_char[(unsigned char)*q]) {
	    b->failed = 1;
	    return 0;
	}
    }
    start_op = b->vw.h->nops;
    ctx.vw = &b->vw;
    ctx.ptab = b->ptab;
    ctx.p = expr;
    ctx.tok = MBC_TOK_BAD;
    ctx.unary = 1;
    ctx.tok_var = -1;
    ctx.tok_is_float = 0;
    ctx.tok_val = 0;
    ctx.tok_fval = 0.0;
    ctx.var_used = b->var_used;
    ctx.write_count = 0;
    ctx.scalar_mask = 0;
    ctx.last_write_op = -1;
    ctx.failed = 0;

    mbc_next(&ctx);
    if (ctx.failed || ctx.tok == EOI) {
	b->failed = 1;
	return 0;
    }
    if (!mbc_parse_expr(&ctx, ctx.ptab[COMMA] + 1, 0) ||
	ctx.failed || ctx.tok != EOI) {
	b->failed = 1;
	return 0;
    }
    if (b->vw.h->arr_mask || b->vw.h->func_mask)
	b->vw.h->flags |= MBC_F_MIXED;
    {
	unsigned k;
	for (k = start_op; k < b->vw.h->nops; k++) {
	    unsigned op = b->vw.ops[k] >> 8;
	    if (op == MBC_PUSH_FCONST || op == MBC_LOAD_ARR ||
		op == MBC_POWER || op == MBC_CALL_FUNC ||
		(op >= MBC_STORE_ARR && op <= MBC_C_MOD_ARR))
		b->vw.h->flags |= MBC_F_MIXED;
	}
    }
    b->var_used = ctx.var_used;
    return 1;
}

static int
psh_lvm_compile_cond_operand(struct psh_lvm_builder *b, Eprog prog, wordcode wc)
{
    char sbuf[4];
    const char *raw = psh_lvm_decode_str(prog->strs, wc, sbuf);
    if (!(wc & 1)) {
	/* Plain signed integer literal */
	const char *p = raw;
	int neg = 0, dig = 0;
	zlong v = 0;
	struct mbc_compile_ctx tmp;
	int ci;
	if (*p == '-') { neg = 1; p++; }
	else if (*p == '+') p++;
	while ((unsigned char)(*p - '0') <= 9U && dig < 18) {
	    v = v * 10 + (*p - '0');
	    p++; dig++;
	}
	if (*p != '\0' || dig == 0)
	    return 0;
	if (neg) v = -v;
	tmp.vw = &b->vw;
	tmp.failed = 0;
	ci = mbc_add_const(&tmp, v);
	if (tmp.failed) { b->failed = 1; return 0; }
	psh_lvm_emit(b, MBC_PUSH_CONST, (unsigned)ci);
	return !b->failed;
    }
    /* Simple $var / ${var} / "$var" / "${var}" */
    {
	const char *p = raw;
	int quoted = 0, inbrace = 0;
	const char *idbeg;
	size_t idlen;
	struct mbc_compile_ctx tmp;
	int vi;

	if (*p == Dnull) { quoted = 1; p++; }
	if (*p != (quoted ? Qstring : String))
	    return 0;
	p++;
	if (*p == Inbrace) { inbrace = 1; p++; }
	if (!((unsigned char)*p <= 0x7f &&
	      (typtab[(unsigned char)*p] & IIDENT) && !idigit(*p)))
	    return 0;
	idbeg = p;
	do { p++; } while ((unsigned char)*p <= 0x7f &&
			   (typtab[(unsigned char)*p] & IIDENT));
	idlen = (size_t)(p - idbeg);
	if (inbrace) {
	    if (*p != Outbrace) return 0;
	    p++;
	}
	if (quoted) {
	    if (*p != Dnull) return 0;
	    p++;
	}
	if (*p != '\0')
	    return 0;
	tmp.vw = &b->vw;
	tmp.var_used = b->var_used;
	tmp.failed = 0;
	vi = mbc_add_var(&tmp, idbeg, idlen);
	if (vi < 0 || tmp.failed) { b->failed = 1; return 0; }
	b->var_used = tmp.var_used;
	psh_lvm_emit(b, MBC_LOAD_VAR, (unsigned)vi);
	return !b->failed;
    }
}

static int psh_lvm_compile_list(struct psh_lvm_builder *b, Eprog prog,
				Wordcode pc, Wordcode end);

/* Compile a single command starting at cmd_pc (pointing AT the command wordcode).
 * If want_cond != 0, leaves boolean result (0 or nonzero) on the VM stack;
 * otherwise updates last_status and leaves stack balanced. */
static int
psh_lvm_compile_cmd(struct psh_lvm_builder *b, Eprog prog, Wordcode cmd_pc,
		    int want_cond)
{
    wordcode code = *cmd_pc++;
    int wc = wc_code(code);

    if (b->failed)
	return 0;

    if (wc == WC_ARITH) {
	wordcode awc = *cmd_pc;
	char sbuf[4];
	const char *expr;
	if (awc & 1) {
	    b->failed = 1;
	    return 0;
	}
	expr = psh_lvm_decode_str(prog->strs, awc, sbuf);
	if (!psh_lvm_compile_expr(b, expr))
	    return 0;
	if (!want_cond)
	    psh_lvm_emit(b, LVM_SET_STATUS, 0);
	return !b->failed;
    }

    if (wc == WC_COND) {
	int ctype = WC_COND_TYPE(code);
	unsigned cmp_op;
	if (ctype < COND_EQ || ctype > COND_GE) {
	    b->failed = 1;
	    return 0;
	}
	if (!psh_lvm_compile_cond_operand(b, prog, cmd_pc[0]) ||
	    !psh_lvm_compile_cond_operand(b, prog, cmd_pc[1])) {
	    b->failed = 1;
	    return 0;
	}
	switch (ctype) {
	case COND_EQ: cmp_op = MBC_DEQ; break;
	case COND_NE: cmp_op = MBC_NEQ; break;
	case COND_LT: cmp_op = MBC_LES; break;
	case COND_GT: cmp_op = MBC_GRE; break;
	case COND_LE: cmp_op = MBC_LEQ; break;
	default:      cmp_op = MBC_GEQ; break;
	}
	psh_lvm_emit(b, cmp_op, 0);
	if (!want_cond)
	    psh_lvm_emit(b, LVM_SET_STATUS, 0);
	return !b->failed;
    }

    if (wc == WC_SIMPLE) {
	int argc = WC_SIMPLE_ARGC(code);
	wordcode cwc;
	char sbuf[4];
	const char *cmd;
	if (argc != 1 && argc != 2) {
	    b->failed = 1;
	    return 0;
	}
	cwc = *cmd_pc;
	if (cwc & 1) {
	    b->failed = 1;
	    return 0;
	}
	cmd = psh_lvm_decode_str(prog->strs, cwc, sbuf);
	if (strcmp(cmd, "break") == 0 || strcmp(cmd, "continue") == 0) {
	    Builtin bn;
	    int is_break = (cmd[0] == 'b');
	    int lvl = 1, j;
	    struct psh_lvm_loop_frame *f;
	    if (want_cond || b->depth <= 0 ||
		shfunctab->getnode(shfunctab, cmd) ||
		!(bn = (Builtin)builtintab->getnode(builtintab, cmd)) ||
		(bn->node.flags & DISABLED)) {
		b->failed = 1;
		return 0;
	    }
	    if (argc == 2) {
		wordcode awc2 = cmd_pc[1];
		char abuf[4];
		const char *as;
		if (awc2 & 1) {
		    b->failed = 1;
		    return 0;
		}
		as = psh_lvm_decode_str(prog->strs, awc2, abuf);
		if (!as[0] || as[0] < '1' || as[0] > '9' || as[1] != '\0') {
		    b->failed = 1;
		    return 0;
		}
		lvl = as[0] - '0';
		if (lvl > b->depth) {
		    b->failed = 1;
		    return 0;
		}
	    }
	    if (is_break)
		psh_lvm_emit(b, LVM_SET_LIT_STATUS, 0);
	    j = psh_lvm_emit(b, MBC_JMP, 0);
	    f = &b->frames[b->depth - lvl];
	    if (is_break) {
		if (f->n_breaks >= PSH_LVM_MAX_PATCH) {
		    b->failed = 1;
		    return 0;
		}
		f->break_patches[f->n_breaks++] = j;
	    } else {
		if (f->n_conts >= PSH_LVM_MAX_PATCH) {
		    b->failed = 1;
		    return 0;
		}
		f->cont_patches[f->n_conts++] = j;
	    }
	    return !b->failed;
	}
	if (argc != 1) {
	    b->failed = 1;
	    return 0;
	}
	if ((cmd[0] == ':' && cmd[1] == '\0') || strcmp(cmd, "true") == 0) {
	    Builtin bn;
	    if (shfunctab->getnode(shfunctab, cmd) ||
		!(bn = (Builtin)builtintab->getnode(builtintab, cmd)) ||
		(bn->node.flags & DISABLED)) {
		b->failed = 1;
		return 0;
	    }
	    if (want_cond) {
		struct mbc_compile_ctx tmp;
		int ci;
		tmp.vw = &b->vw;
		tmp.failed = 0;
		ci = mbc_add_const(&tmp, 1);
		if (tmp.failed) { b->failed = 1; return 0; }
		psh_lvm_emit(b, MBC_PUSH_CONST, (unsigned)ci);
	    } else {
		psh_lvm_emit(b, LVM_SET_LIT_STATUS, 0);
	    }
	    return !b->failed;
	}
	if (strcmp(cmd, "false") == 0) {
	    Builtin bn;
	    if (shfunctab->getnode(shfunctab, cmd) ||
		!(bn = (Builtin)builtintab->getnode(builtintab, cmd)) ||
		(bn->node.flags & DISABLED)) {
		b->failed = 1;
		return 0;
	    }
	    if (want_cond) {
		struct mbc_compile_ctx tmp;
		int ci;
		tmp.vw = &b->vw;
		tmp.failed = 0;
		ci = mbc_add_const(&tmp, 0);
		if (tmp.failed) { b->failed = 1; return 0; }
		psh_lvm_emit(b, MBC_PUSH_CONST, (unsigned)ci);
	    } else {
		psh_lvm_emit(b, LVM_SET_LIT_STATUS, 1);
	    }
	    return !b->failed;
	}
	b->failed = 1;
	return 0;
    }

    if (wc == WC_IF && !want_cond) {
	Wordcode if_end = cmd_pc + WC_IF_SKIP(code);
	Wordcode p = cmd_pc;
	int end_jumps[16];
	int n_end_jumps = 0;
	int has_else = 0;

	while (p < if_end) {
	    wordcode ic = *p++;
	    int itype;
	    Wordcode next_branch;
	    if (wc_code(ic) != WC_IF) {
		b->failed = 1;
		return 0;
	    }
	    itype = WC_IF_TYPE(ic);
	    next_branch = p + WC_IF_SKIP(ic);
	    if (itype == WC_IF_ELSE) {
		has_else = 1;
		if (!psh_lvm_compile_list(b, prog, p, next_branch))
		    return 0;
		p = next_branch;
		break;
	    }
	    /* Condition list must be a single WC_ARITH statement. */
	    {
		Wordcode cp = p;
		wordcode lc = *cp++;
		int ltype;
		Wordcode cond_end;
		int jz_idx;

		if (wc_code(lc) != WC_LIST) {
		    b->failed = 1;
		    return 0;
		}
		ltype = WC_LIST_TYPE(lc);
		if (!(ltype & Z_END) || (ltype & (Z_TIMED | Z_ASYNC | Z_DISOWN))) {
		    b->failed = 1;
		    return 0;
		}
		if (ltype & Z_SIMPLE) {
		    cond_end = cp + WC_LIST_SKIP(lc);
		    cp++; /* skip lineno */
		    if (!psh_lvm_compile_cmd(b, prog, cp, 1))
			return 0;
		} else {
		    wordcode sc = *cp++;
		    if (wc_code(sc) != WC_SUBLIST ||
			WC_SUBLIST_TYPE(sc) != WC_SUBLIST_END ||
			(WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_NOT)) {
			b->failed = 1;
			return 0;
		    }
		    cond_end = cp + WC_SUBLIST_SKIP(sc);
		    if (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_SIMPLE) {
			cp++; /* skip lineno */
			if (!psh_lvm_compile_cmd(b, prog, cp, 1))
			    return 0;
		    } else {
			wordcode pc2 = *cp++;
			if (wc_code(pc2) != WC_PIPE ||
			    WC_PIPE_TYPE(pc2) != WC_PIPE_END) {
			    b->failed = 1;
			    return 0;
			}
			if (!psh_lvm_compile_cmd(b, prog, cp, 1))
			    return 0;
		    }
		}
		jz_idx = psh_lvm_emit(b, MBC_JZ_POP, 0);
		if (!psh_lvm_compile_list(b, prog, cond_end, next_branch))
		    return 0;
		if (n_end_jumps >= 16) {
		    b->failed = 1;
		    return 0;
		}
		end_jumps[n_end_jumps++] = psh_lvm_emit(b, MBC_JMP, 0);
		psh_lvm_patch(b, jz_idx, (int)b->vw.h->nops);
		p = next_branch;
	    }
	}
	if (!has_else) {
	    /* If no branch ran, Zsh sets lastval = 0 for if..fi */
	    psh_lvm_emit(b, LVM_SET_LIT_STATUS, 0);
	}
	{
	    int target = (int)b->vw.h->nops;
	    int k;
	    for (k = 0; k < n_end_jumps; k++)
		psh_lvm_patch(b, end_jumps[k], target);
	}
	return !b->failed;
    }

    if (wc == WC_FOR && !want_cond && WC_FOR_TYPE(code) == WC_FOR_COND) {
	Wordcode for_end = cmd_pc + WC_FOR_SKIP(code);
	wordcode init_wc = cmd_pc[0], cond_wc = cmd_pc[1], adv_wc = cmd_pc[2];
	char sb1[4], sb2[4], sb3[4];
	const char *init_s, *cond_s, *adv_s;
	int cond_lbl, jz_idx = -1, adv_lbl, exit_lbl, k;
	struct psh_lvm_loop_frame *fr;

	if ((init_wc & 1) || (cond_wc & 1) || (adv_wc & 1) ||
	    b->depth >= PSH_LVM_MAX_DEPTH) {
	    b->failed = 1;
	    return 0;
	}
	init_s = psh_lvm_decode_str(prog->strs, init_wc, sb1);
	cond_s = psh_lvm_decode_str(prog->strs, cond_wc, sb2);
	adv_s  = psh_lvm_decode_str(prog->strs, adv_wc, sb3);

	while (iblank(*init_s)) init_s++;
	if (*init_s) {
	    if (!psh_lvm_compile_expr(b, init_s))
		return 0;
	    psh_lvm_emit(b, MBC_POP, 0);
	}
	psh_lvm_emit(b, LVM_SET_LIT_STATUS, 0);

	fr = &b->frames[b->depth++];
	fr->n_breaks = 0;
	fr->n_conts = 0;

	cond_lbl = (int)b->vw.h->nops;
	while (iblank(*cond_s)) cond_s++;
	if (*cond_s) {
	    if (!psh_lvm_compile_expr(b, cond_s)) {
		b->depth--;
		return 0;
	    }
	    jz_idx = psh_lvm_emit(b, MBC_JZ_POP, 0);
	}
	if (!psh_lvm_compile_list(b, prog, cmd_pc + 3, for_end)) {
	    b->depth--;
	    return 0;
	}
	adv_lbl = (int)b->vw.h->nops;
	while (iblank(*adv_s)) adv_s++;
	if (*adv_s) {
	    if (!psh_lvm_compile_expr(b, adv_s)) {
		b->depth--;
		return 0;
	    }
	    psh_lvm_emit(b, MBC_POP, 0);
	}
	psh_lvm_emit(b, MBC_JMP, (unsigned)cond_lbl);
	exit_lbl = (int)b->vw.h->nops;
	if (jz_idx >= 0)
	    psh_lvm_patch(b, jz_idx, exit_lbl);
	for (k = 0; k < fr->n_conts; k++)
	    psh_lvm_patch(b, fr->cont_patches[k], adv_lbl);
	for (k = 0; k < fr->n_breaks; k++)
	    psh_lvm_patch(b, fr->break_patches[k], exit_lbl);
	b->depth--;
	return !b->failed;
    }

    if (wc == WC_WHILE && !want_cond) {
	Wordcode while_end = cmd_pc + WC_WHILE_SKIP(code);
	int isuntil = (WC_WHILE_TYPE(code) == WC_WHILE_UNTIL);
	Wordcode cp = cmd_pc;
	wordcode lc = *cp++;
	int ltype, cond_lbl, j_exit, exit_lbl, k;
	Wordcode body_pc = NULL;
	struct psh_lvm_loop_frame *fr;

	if (b->depth >= PSH_LVM_MAX_DEPTH || wc_code(lc) != WC_LIST) {
	    b->failed = 1;
	    return 0;
	}
	ltype = WC_LIST_TYPE(lc);
	if (!(ltype & Z_END) || (ltype & (Z_TIMED | Z_ASYNC | Z_DISOWN))) {
	    b->failed = 1;
	    return 0;
	}
	psh_lvm_emit(b, LVM_SET_LIT_STATUS, 0);
	fr = &b->frames[b->depth++];
	fr->n_breaks = 0;
	fr->n_conts = 0;

	cond_lbl = (int)b->vw.h->nops;
	if (ltype & Z_SIMPLE) {
	    body_pc = cp + WC_LIST_SKIP(lc);
	    cp++; /* skip lineno */
	    if (!psh_lvm_compile_cmd(b, prog, cp, 1)) {
		b->depth--;
		return 0;
	    }
	} else {
	    wordcode sc = *cp++;
	    if (wc_code(sc) != WC_SUBLIST ||
		WC_SUBLIST_TYPE(sc) != WC_SUBLIST_END ||
		(WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_NOT)) {
		b->depth--;
		b->failed = 1;
		return 0;
	    }
	    body_pc = cp + WC_SUBLIST_SKIP(sc);
	    if (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_SIMPLE) {
		cp++; /* skip lineno */
		if (!psh_lvm_compile_cmd(b, prog, cp, 1)) {
		    b->depth--;
		    return 0;
		}
	    } else {
		wordcode pcode = *cp++;
		if (wc_code(pcode) != WC_PIPE ||
		    WC_PIPE_TYPE(pcode) != WC_PIPE_END ||
		    !psh_lvm_compile_cmd(b, prog, cp, 1)) {
		    b->depth--;
		    b->failed = 1;
		    return 0;
		}
	    }
	}
	j_exit = psh_lvm_emit(b, isuntil ? LVM_JNZ_POP : MBC_JZ_POP, 0);
	if (!psh_lvm_compile_list(b, prog, body_pc, while_end)) {
	    b->depth--;
	    return 0;
	}
	psh_lvm_emit(b, MBC_JMP, (unsigned)cond_lbl);
	exit_lbl = (int)b->vw.h->nops;
	psh_lvm_patch(b, j_exit, exit_lbl);
	for (k = 0; k < fr->n_conts; k++)
	    psh_lvm_patch(b, fr->cont_patches[k], cond_lbl);
	for (k = 0; k < fr->n_breaks; k++)
	    psh_lvm_patch(b, fr->break_patches[k], exit_lbl);
	b->depth--;
	return !b->failed;
    }

    b->failed = 1;
    return 0;
}

static int
psh_lvm_compile_list(struct psh_lvm_builder *b, Eprog prog,
		     Wordcode pc, Wordcode end)
{
    while (pc < end && !b->failed) {
	wordcode lc = *pc++;
	int ltype;
	if (wc_code(lc) == WC_END)
	    break;
	if (wc_code(lc) != WC_LIST) {
	    b->failed = 1;
	    return 0;
	}
	ltype = WC_LIST_TYPE(lc);
	if (ltype & (Z_TIMED | Z_ASYNC | Z_DISOWN)) {
	    b->failed = 1;
	    return 0;
	}
	if (ltype & Z_SIMPLE) {
	    Wordcode next = pc + WC_LIST_SKIP(lc);
	    pc++; /* skip lineno */
	    if (!psh_lvm_compile_cmd(b, prog, pc, 0))
		return 0;
	    pc = next;
	} else {
	    int exit_jumps[16];
	    int n_exits = 0;
	    for (;;) {
		wordcode sc = *pc++;
		int stype, sflags;
		Wordcode next;
		if (wc_code(sc) != WC_SUBLIST) {
		    b->failed = 1;
		    return 0;
		}
		stype = WC_SUBLIST_TYPE(sc);
		sflags = WC_SUBLIST_FLAGS(sc);
		if (sflags & WC_SUBLIST_NOT) {
		    b->failed = 1;
		    return 0;
		}
		next = pc + WC_SUBLIST_SKIP(sc);
		if (stype == WC_SUBLIST_END) {
		    if (sflags & WC_SUBLIST_SIMPLE) {
			pc++; /* skip lineno */
			if (!psh_lvm_compile_cmd(b, prog, pc, 0))
			    return 0;
		    } else {
			wordcode pcode = *pc++;
			if (wc_code(pcode) != WC_PIPE ||
			    WC_PIPE_TYPE(pcode) != WC_PIPE_END) {
			    b->failed = 1;
			    return 0;
			}
			if (!psh_lvm_compile_cmd(b, prog, pc, 0))
			    return 0;
		    }
		    pc = next;
		    break;
		} else if (stype == WC_SUBLIST_AND || stype == WC_SUBLIST_OR) {
		    /* Support simple `(( cond )) && stmt` and `(( cond )) || stmt`
		     * when the following sublist is WC_SUBLIST_END. */
		    int jidx;
		    if (sflags & WC_SUBLIST_SIMPLE) {
			pc++; /* skip lineno */
			if (!psh_lvm_compile_cmd(b, prog, pc, 1))
			    return 0;
		    } else {
			wordcode pcode = *pc++;
			if (wc_code(pcode) != WC_PIPE ||
			    WC_PIPE_TYPE(pcode) != WC_PIPE_END) {
			    b->failed = 1;
			    return 0;
			}
			if (!psh_lvm_compile_cmd(b, prog, pc, 1))
			    return 0;
		    }
		    if (next >= end || wc_code(*next) != WC_SUBLIST ||
			WC_SUBLIST_TYPE(*next) != WC_SUBLIST_END) {
			b->failed = 1;
			return 0;
		    }
		    if (stype == WC_SUBLIST_AND) {
			psh_lvm_emit(b, LVM_SET_LIT_STATUS, 1);
			jidx = psh_lvm_emit(b, MBC_JZ_POP, 0);
		    } else {
			psh_lvm_emit(b, LVM_SET_LIT_STATUS, 0);
			jidx = psh_lvm_emit(b, LVM_JNZ_POP, 0);
		    }
		    if (n_exits >= 16) {
			b->failed = 1;
			return 0;
		    }
		    exit_jumps[n_exits++] = jidx;
		    pc = next;
		} else {
		    b->failed = 1;
		    return 0;
		}
	    }
	    {
		int target = (int)b->vw.h->nops;
		int k;
		for (k = 0; k < n_exits; k++)
		    psh_lvm_patch(b, exit_jumps[k], target);
	    }
	}
	if (ltype & Z_END)
	    break;
    }
    return !b->failed;
}

/* Execute a compiled pure-integer loop program with all variables unboxed in
 * local `zlong regs[PSH_LVM_MAX_VARS]`. Flushes written variables on exit. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("no-crossjumping")))
#endif
static int
psh_lvm_run_int(struct psh_lvm_entry *e)
{
    Param pms[PSH_LVM_MAX_VARS];
    zlong regs[PSH_LVM_MAX_VARS];
    zlong stk[128];
    int sp = 0;
    const unsigned short *ops = e->ops;
    const union mbc_const *consts = e->consts;
    unsigned nvars = e->h.nvars;
    unsigned wmask = e->h.write_mask;
    unsigned i;
    int last_status = 0;
    unsigned int tick = 0;

    for (i = 0; i < nvars; i++) {
	Param pm = mbc_lookup_param(e->var_buf + e->var_off[i], e->var_hash[i]);
	if (wmask & (1U << i)) {
	    if (!mbc_is_writable_int(pm)) {
		if (mbc_is_writable_num(pm) == 2)
		    return -1; /* float target -> try mixed Loop VM */
		return 0;
	    }
	    pms[i] = pm;
	    regs[i] = pm->u.val;
	} else {
	    int pmt;
	    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL)))
		return 0;
	    pmt = PM_TYPE(pm->node.flags);
	    if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu) {
		pms[i] = pm;
		regs[i] = pm->u.val;
	    } else if (pmt == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
		const char *sv = pm->u.str;
		if (!sv || !*sv) {
		    pms[i] = pm;
		    regs[i] = 0;
		} else if (math_parse_plain_decimal(sv, &regs[i])) {
		    pms[i] = pm;
		} else {
		    return -1; /* may be float scalar -> try mixed Loop VM */
		}
	    } else if ((pmt == PM_FFLOAT || pmt == PM_EFLOAT) &&
		       pm->gsu.f == &stdfloat_gsu) {
		return -1;
	    } else {
		return 0;
	    }
	}
    }

#if PSH_HAVE_X64_JIT
    if (e->site) {
	if (e->jit_int_state == 0) {
	    struct psh_jit_lvm_spec spec;
	    memset(&spec, 0, sizeof(spec));
	    spec.ops = e->ops;
	    spec.nops = e->h.nops;
	    spec.consts = e->consts;
	    spec.const_fmask = e->h.const_fmask;
	    spec.nvars = nvars;
	    spec.write_mask = wmask;
	    e->jit_int_fn = psh_jit_compile_lvm_int(&spec);
	    e->jit_int_state = e->jit_int_fn ? 1 : 2;
	}
	if (e->jit_int_fn) {
	    int jrc = e->jit_int_fn(regs, &last_status);
	    for (i = 0; i < nvars; i++)
		if (wmask & (1U << i))
		    pms[i]->u.val = regs[i];
	    if (jrc == PSH_JIT_RET_OK) {
		lastval = last_status;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_DIVZERO) {
		zerr("division by zero");
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_INTR) {
		if (breaks)
		    breaks--;
		lastval = errflag ? 1 : last_status;
		return 1;
	    }
	    /* PSH_JIT_RET_FALLBACK (e.g. negative/large power): retry in mixed VM */
	    return -1;
	}
    }
#endif

#ifdef __GNUC__
    {
	static const void *const lvm_dispatch[] = {
	    [MBC_HALT]          = &&l_halt,
	    [MBC_PUSH_CONST]    = &&l_push_const,
	    [MBC_PUSH_FCONST]   = &&l_bad,
	    [MBC_LOAD_VAR]      = &&l_load_var,
	    [MBC_STORE_VAR]     = &&l_store_var,
	    [MBC_PREINC]        = &&l_preinc,
	    [MBC_PREDEC]        = &&l_predec,
	    [MBC_POSTINC]       = &&l_postinc,
	    [MBC_POSTDEC]       = &&l_postdec,
	    [MBC_C_ADD]         = &&l_c_add,
	    [MBC_C_SUB]         = &&l_c_sub,
	    [MBC_C_MUL]         = &&l_c_mul,
	    [MBC_C_DIV]         = &&l_c_div,
	    [MBC_C_MOD]         = &&l_c_mod,
	    [MBC_C_AND]         = &&l_c_and,
	    [MBC_C_XOR]         = &&l_c_xor,
	    [MBC_C_OR]          = &&l_c_or,
	    [MBC_C_SHL]         = &&l_c_shl,
	    [MBC_C_SHR]         = &&l_c_shr,
	    [MBC_NEG]           = &&l_neg,
	    [MBC_NOT]           = &&l_not,
	    [MBC_COMP]          = &&l_comp,
	    [MBC_TOBOOL]        = &&l_tobool,
	    [MBC_POP]           = &&l_pop,
	    [MBC_ADD]           = &&l_add,
	    [MBC_SUB]           = &&l_sub,
	    [MBC_MUL]           = &&l_mul,
	    [MBC_DIV]           = &&l_div,
	    [MBC_MOD]           = &&l_mod,
	    [MBC_AND]           = &&l_and,
	    [MBC_XOR]           = &&l_xor,
	    [MBC_OR]            = &&l_or,
	    [MBC_SHL]           = &&l_shl,
	    [MBC_SHR]           = &&l_shr,
	    [MBC_LES]           = &&l_les,
	    [MBC_LEQ]           = &&l_leq,
	    [MBC_GRE]           = &&l_gre,
	    [MBC_GEQ]           = &&l_geq,
	    [MBC_DEQ]           = &&l_deq,
	    [MBC_NEQ]           = &&l_neq,
	    [MBC_DXOR]          = &&l_dxor,
	    [MBC_POWER]         = &&l_power,
	    [MBC_JZ_KEEP]       = &&l_jz_keep,
	    [MBC_JNZ_ONE]       = &&l_jnz_one,
	    [MBC_JZ_POP]        = &&l_jz_pop,
	    [MBC_JMP]           = &&l_jmp,
	    [MBC_LOAD_ARR]      = &&l_bad,
	    [MBC_CALL_FUNC]     = &&l_bad,
	    [MBC_STORE_ARR]     = &&l_bad,
	    [MBC_PREINC_ARR]    = &&l_bad,
	    [MBC_PREDEC_ARR]    = &&l_bad,
	    [MBC_POSTINC_ARR]   = &&l_bad,
	    [MBC_POSTDEC_ARR]   = &&l_bad,
	    [MBC_C_ADD_ARR]     = &&l_bad,
	    [MBC_C_SUB_ARR]     = &&l_bad,
	    [MBC_C_MUL_ARR]     = &&l_bad,
	    [MBC_C_DIV_ARR]     = &&l_bad,
	    [MBC_C_MOD_ARR]     = &&l_bad,
	    [LVM_SET_STATUS]    = &&l_set_status,
	    [LVM_SET_LIT_STATUS]= &&l_set_lit_status,
	    [LVM_JNZ_POP]       = &&l_jnz_pop,
	};
	const unsigned short *ip = ops;
	unsigned short ins;
	unsigned arg;

#define LVM_NEXT() do { \
    ins = *ip++; \
    arg = ins & 0xffU; \
    goto *lvm_dispatch[ins >> 8]; \
} while (0)

	LVM_NEXT();

    l_push_const:
	stk[sp++] = consts[arg].l;
	LVM_NEXT();
    l_load_var:
	stk[sp++] = regs[arg];
	LVM_NEXT();
    l_store_var:
	regs[arg] = stk[sp - 1];
	LVM_NEXT();
    l_preinc:
	regs[arg] = (zlong)((zulong)regs[arg] + 1);
	stk[sp++] = regs[arg];
	LVM_NEXT();
    l_predec:
	regs[arg] = (zlong)((zulong)regs[arg] - 1);
	stk[sp++] = regs[arg];
	LVM_NEXT();
    l_postinc:
	stk[sp++] = regs[arg];
	regs[arg] = (zlong)((zulong)regs[arg] + 1);
	LVM_NEXT();
    l_postdec:
	stk[sp++] = regs[arg];
	regs[arg] = (zlong)((zulong)regs[arg] - 1);
	LVM_NEXT();
    l_c_add:
	regs[arg] = (zlong)((zulong)regs[arg] + (zulong)stk[sp - 1]);
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_sub:
	regs[arg] = (zlong)((zulong)regs[arg] - (zulong)stk[sp - 1]);
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_mul:
	regs[arg] = (zlong)((zulong)regs[arg] * (zulong)stk[sp - 1]);
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_div: {
	zlong rhs = stk[sp - 1];
	if (rhs == 0)
	    goto l_divzero;
	regs[arg] = (rhs == -1) ? (zlong)(-(zulong)regs[arg]) : (regs[arg] / rhs);
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    }
    l_c_mod: {
	zlong rhs = stk[sp - 1];
	if (rhs == 0)
	    goto l_divzero;
	regs[arg] = (rhs == -1) ? 0 : (regs[arg] % rhs);
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    }
    l_c_and:
	regs[arg] &= stk[sp - 1];
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_xor:
	regs[arg] ^= stk[sp - 1];
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_or:
	regs[arg] |= stk[sp - 1];
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_shl:
	regs[arg] = regs[arg] << stk[sp - 1];
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_c_shr:
	regs[arg] = regs[arg] >> stk[sp - 1];
	stk[sp - 1] = regs[arg];
	LVM_NEXT();
    l_neg:
	stk[sp - 1] = (zlong)(-(zulong)stk[sp - 1]);
	LVM_NEXT();
    l_not:
	stk[sp - 1] = !stk[sp - 1];
	LVM_NEXT();
    l_comp:
	stk[sp - 1] = ~stk[sp - 1];
	LVM_NEXT();
    l_tobool:
	stk[sp - 1] = (stk[sp - 1] != 0);
	LVM_NEXT();
    l_pop:
	sp--;
	LVM_NEXT();
    l_add:
	sp--; stk[sp - 1] = (zlong)((zulong)stk[sp - 1] + (zulong)stk[sp]);
	LVM_NEXT();
    l_sub:
	sp--; stk[sp - 1] = (zlong)((zulong)stk[sp - 1] - (zulong)stk[sp]);
	LVM_NEXT();
    l_mul:
	sp--; stk[sp - 1] = (zlong)((zulong)stk[sp - 1] * (zulong)stk[sp]);
	LVM_NEXT();
    l_div: {
	zlong rhs = stk[--sp];
	if (rhs == 0)
	    goto l_divzero;
	stk[sp - 1] = (rhs == -1) ? (zlong)(-(zulong)stk[sp - 1]) : (stk[sp - 1] / rhs);
	LVM_NEXT();
    }
    l_mod: {
	zlong rhs = stk[--sp];
	if (rhs == 0)
	    goto l_divzero;
	stk[sp - 1] = (rhs == -1) ? 0 : (stk[sp - 1] % rhs);
	LVM_NEXT();
    }
    l_and:
	sp--; stk[sp - 1] &= stk[sp];
	LVM_NEXT();
    l_xor:
	sp--; stk[sp - 1] ^= stk[sp];
	LVM_NEXT();
    l_or:
	sp--; stk[sp - 1] |= stk[sp];
	LVM_NEXT();
    l_shl:
	sp--; stk[sp - 1] = stk[sp - 1] << stk[sp];
	LVM_NEXT();
    l_shr:
	sp--; stk[sp - 1] = stk[sp - 1] >> stk[sp];
	LVM_NEXT();
    l_les:
	sp--; stk[sp - 1] = (stk[sp - 1] < stk[sp]);
	LVM_NEXT();
    l_leq:
	sp--; stk[sp - 1] = (stk[sp - 1] <= stk[sp]);
	LVM_NEXT();
    l_gre:
	sp--; stk[sp - 1] = (stk[sp - 1] > stk[sp]);
	LVM_NEXT();
    l_geq:
	sp--; stk[sp - 1] = (stk[sp - 1] >= stk[sp]);
	LVM_NEXT();
    l_deq:
	sp--; stk[sp - 1] = (stk[sp - 1] == stk[sp]);
	LVM_NEXT();
    l_neq:
	sp--; stk[sp - 1] = (stk[sp - 1] != stk[sp]);
	LVM_NEXT();
    l_dxor:
	sp--; stk[sp - 1] = ((stk[sp - 1] != 0) ^ (stk[sp] != 0));
	LVM_NEXT();
    l_power: {
	zlong ex = stk[--sp];
	zlong base = stk[sp - 1];
	if (ex < 0 || ex > 62)
	    goto l_bad;
	{
	    zulong ures = 1, ubase = (zulong)base;
	    while (ex > 0) {
		if (ex & 1)
		    ures *= ubase;
		ex >>= 1;
		if (ex)
		    ubase *= ubase;
	    }
	    stk[sp - 1] = (zlong)ures;
	}
	LVM_NEXT();
    }
    l_jz_keep:
	if (stk[sp - 1] == 0)
	    ip = ops + arg;
	else
	    sp--;
	LVM_NEXT();
    l_jnz_one:
	if (stk[sp - 1] != 0) {
	    stk[sp - 1] = 1;
	    ip = ops + arg;
	} else
	    sp--;
	LVM_NEXT();
    l_jz_pop:
	if (stk[--sp] == 0)
	    ip = ops + arg;
	LVM_NEXT();
    l_jnz_pop:
	if (stk[--sp] != 0)
	    ip = ops + arg;
	LVM_NEXT();
    l_jmp: {
	const unsigned short *target = ops + arg;
	if (target <= ip) {
	    if (__builtin_expect((++tick & 8191U) == 0, 0)) {
		if (errflag || breaks || retflag)
		    goto l_interrupted;
	    }
	}
	ip = target;
	LVM_NEXT();
    }
    l_set_status:
	last_status = (stk[--sp] == 0) ? 1 : 0;
	LVM_NEXT();
    l_set_lit_status:
	last_status = (int)arg;
	LVM_NEXT();
    l_divzero:
	for (i = 0; i < nvars; i++)
	    if (wmask & (1U << i))
		pms[i]->u.val = regs[i];
	zerr("division by zero");
	errflag |= ERRFLAG_ERROR;
	lastval = 1;
	return 1;
    l_interrupted:
	for (i = 0; i < nvars; i++)
	    if (wmask & (1U << i))
		pms[i]->u.val = regs[i];
	if (breaks)
	    breaks--;
	lastval = errflag ? 1 : last_status;
	return 1;
    l_bad:
	return 0;
    l_halt:
	for (i = 0; i < nvars; i++)
	    if (wmask & (1U << i))
		pms[i]->u.val = regs[i];
	lastval = last_status;
	return 1;
#undef LVM_NEXT
    }
#else
    return 0;
#endif
}

/* Phase E2 mixed int/float + read-only array Loop VM. */
static int
psh_lvm_run_mixed(struct psh_lvm_entry *e)
{
    Param pms[PSH_LVM_MAX_VARS];
    unsigned char vkind[PSH_LVM_MAX_VARS]; /* 1=int, 2=float, 3=arr, 4=func */
    mnumber regs[PSH_LVM_MAX_VARS];
    struct psh_num_arr_view arr_views[PSH_LVM_MAX_VARS];
    MathFunc funcs[PSH_LVM_MAX_VARS];
    mnumber stk[128];
    int sp = 0;
    const unsigned short *ops = e->ops;
    const union mbc_const *consts = e->consts;
    unsigned nvars = e->h.nvars;
    unsigned wmask = e->h.write_mask;
    unsigned amask = e->h.arr_mask;
    unsigned fmask = e->h.func_mask;
    unsigned i;
    int last_status = 0;
    unsigned int tick = 0;
    const unsigned short *ip = ops;

    if (e->h.const_fmask) {
#ifdef PSH_MATH_LOCALE_OBJECT
	if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE)
	    return 0;
#endif
	if ((e->h.flags & MBC_F_FROUND_NEAREST) &&
	    psh_fegetround() != FE_TONEAREST)
	    return 0;
    }
    if (amask && isset(KSHARRAYS))
	return 0;

    for (i = 0; i < nvars; i++) {
	funcs[i] = NULL;
	pms[i] = NULL;
	if (fmask & (1U << i)) {
	    const char *fname = e->var_buf + e->var_off[i];
	    MathFunc f = getmathfunc((char *)fname, 0);
	    if (!f || (f->flags & (MFF_STR | MFF_USERFUNC)))
		return 0;
	    funcs[i] = f;
	    vkind[i] = 4;
	} else if (amask & (1U << i)) {
	    Param pm = mbc_lookup_param(e->var_buf + e->var_off[i], e->var_hash[i]);
	    if (wmask & (1U << i)) {
		if (!mbc_is_writable_arr(pm))
		    return 0;
		psh_slab_materialize(pm);
	    } else {
		if (!pm || PM_TYPE(pm->node.flags) != PM_ARRAY ||
		    pm->gsu.a != &stdarray_gsu ||
		    (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|PM_TIED)))
		    return 0;
	    }
	    if (!psh_num_arr_acquire(pm, &arr_views[i]))
		return 0;
	    pms[i] = pm;
	    vkind[i] = 3;
	} else if (wmask & (1U << i)) {
	    Param pm = mbc_lookup_param(e->var_buf + e->var_off[i], e->var_hash[i]);
	    int k = mbc_is_writable_num(pm);
	    if (!k)
		return 0;
	    pms[i] = pm;
	    vkind[i] = (unsigned char)k;
	    if (k == 1) {
		regs[i].type = MN_INTEGER;
		regs[i].u.l = pm->u.val;
	    } else {
		regs[i].type = MN_FLOAT;
		regs[i].u.d = pm->u.dval;
	    }
	} else {
	    Param pm = mbc_lookup_param(e->var_buf + e->var_off[i], e->var_hash[i]);
	    int pmt;
	    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL)))
		return 0;
	    pmt = PM_TYPE(pm->node.flags);
	    if (pmt == PM_INTEGER && pm->gsu.i == &stdinteger_gsu) {
		pms[i] = pm;
		vkind[i] = 1;
		regs[i].type = MN_INTEGER;
		regs[i].u.l = pm->u.val;
	    } else if ((pmt == PM_FFLOAT || pmt == PM_EFLOAT) &&
		       pm->gsu.f == &stdfloat_gsu) {
		pms[i] = pm;
		vkind[i] = 2;
		regs[i].type = MN_FLOAT;
		regs[i].u.d = pm->u.dval;
	    } else if (pmt == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
		if (!mbc_parse_elem_num(pm->u.str, &regs[i]))
		    return 0;
		pms[i] = pm;
		vkind[i] = (regs[i].type == MN_INTEGER) ? 1 : 2;
	    } else {
		return 0;
	    }
	}
    }

    if (fmask) {
	unsigned k;
	for (k = 0; k < e->h.nops; k++) {
	    if ((ops[k] >> 8) == MBC_CALL_FUNC) {
		unsigned a = ops[k] & 0xffU;
		MathFunc f = funcs[a >> 2];
		int ac = (int)(a & 3U);
		if (!f || ac < f->minargs || (f->maxargs >= 0 && ac > f->maxargs))
		    return 0;
	    }
	}
    }

#if PSH_HAVE_X64_JIT
    if (e->site) {
	uint64_t vk_sig = 0;
	for (i = 0; i < nvars; i++)
	    vk_sig |= ((uint64_t)vkind[i] & 0xfULL) << (i * 4U);
	if (e->jit_mixed_state == 0 ||
	    (e->jit_mixed_state == 1 && e->jit_vkind_sig != vk_sig)) {
	    struct psh_jit_lvm_spec spec;
	    memset(&spec, 0, sizeof(spec));
	    spec.ops = e->ops;
	    spec.nops = e->h.nops;
	    spec.consts = e->consts;
	    spec.const_fmask = e->h.const_fmask;
	    spec.nvars = nvars;
	    spec.write_mask = wmask;
	    spec.arr_mask = amask;
	    spec.func_mask = fmask;
	    spec.vkind = vkind;
	    spec.var_buf = e->var_buf;
	    spec.var_off = e->var_off;
	    spec.funcs = funcs;
	    e->jit_mixed_fn = psh_jit_compile_lvm_mixed(&spec);
	    e->jit_vkind_sig = vk_sig;
	    e->jit_mixed_state = e->jit_mixed_fn ? 1 : 2;
	}
	if (e->jit_mixed_fn && e->jit_vkind_sig == vk_sig) {
	    struct psh_jit_mixed_ctx jctx;
	    int jrc;
	    jctx.regs = regs;
	    jctx.vkind = vkind;
	    jctx.pms = pms;
	    jctx.arr_views = arr_views;
	    jctx.funcs = funcs;
	    jctx.var_buf = e->var_buf;
	    jctx.var_off = e->var_off;
	    jctx.nvars = nvars;
	    jctx.write_mask = wmask;
	    jctx.arr_mask = amask;
	    jctx.last_status = 0;
	    jctx.err_name = NULL;
	    jrc = e->jit_mixed_fn(&jctx);
	    for (i = 0; i < nvars; i++) {
		if ((wmask & (1U << i)) && !(amask & (1U << i))) {
		    if (vkind[i] == 1) pms[i]->u.val = regs[i].u.l;
		    else pms[i]->u.dval = regs[i].u.d;
		}
	    }
	    if (jrc == PSH_JIT_RET_OK) {
		lastval = jctx.last_status;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_INTR) {
		if (breaks)
		    breaks--;
		lastval = errflag ? 1 : jctx.last_status;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_DIVZERO) {
		zerr("division by zero");
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_INT_EXP) {
		zerr("integer expected");
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_IMAG_POW) {
		zerr("bad math expression: imaginary power");
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    if (jrc == PSH_JIT_RET_BAD_SUB) {
		zerr("%s: assignment to invalid subscript range",
		     jctx.err_name ? jctx.err_name : "");
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    /* PSH_JIT_RET_ERRFLAG */
	    lastval = 1;
	    return 1;
	}
    }
#endif

#define LVM_FLUSH_REGS() do { \
    unsigned _fi; \
    for (_fi = 0; _fi < nvars; _fi++) { \
	if ((wmask & (1U << _fi)) && !(amask & (1U << _fi))) { \
	    if (vkind[_fi] == 1) pms[_fi]->u.val = regs[_fi].u.l; \
	    else pms[_fi]->u.dval = regs[_fi].u.d; \
	} \
    } \
} while (0)

#define LVM_STORE_REG(idx, val) do { \
    mnumber _v = (val); \
    if (vkind[idx] == 1) { \
	regs[idx].type = MN_INTEGER; \
	regs[idx].u.l = (_v.type == MN_INTEGER) ? _v.u.l : (zlong)_v.u.d; \
    } else { \
	regs[idx].type = MN_FLOAT; \
	regs[idx].u.d = (_v.type == MN_INTEGER) ? (double)_v.u.l : _v.u.d; \
    } \
} while (0)

    for (;;) {
	unsigned short ins = *ip++;
	unsigned op = ins >> 8;
	unsigned arg = ins & 0xffU;

	switch (op) {
	case MBC_HALT:
	    LVM_FLUSH_REGS();
	    lastval = last_status;
	    return 1;
	case MBC_PUSH_CONST:
	    stk[sp].type = MN_INTEGER;
	    stk[sp++].u.l = consts[arg].l;
	    break;
	case MBC_PUSH_FCONST:
	    stk[sp].type = MN_FLOAT;
	    stk[sp++].u.d = consts[arg].d;
	    break;
	case MBC_LOAD_VAR:
	    stk[sp++] = regs[arg];
	    break;
	case MBC_STORE_VAR:
	    LVM_STORE_REG(arg, stk[sp - 1]);
	    stk[sp - 1] = regs[arg];
	    break;
	case MBC_PREINC:
	    if (vkind[arg] == 1) regs[arg].u.l = (zlong)((zulong)regs[arg].u.l + 1);
	    else regs[arg].u.d += 1.0;
	    stk[sp++] = regs[arg];
	    break;
	case MBC_PREDEC:
	    if (vkind[arg] == 1) regs[arg].u.l = (zlong)((zulong)regs[arg].u.l - 1);
	    else regs[arg].u.d -= 1.0;
	    stk[sp++] = regs[arg];
	    break;
	case MBC_POSTINC:
	    stk[sp++] = regs[arg];
	    if (vkind[arg] == 1) regs[arg].u.l = (zlong)((zulong)regs[arg].u.l + 1);
	    else regs[arg].u.d += 1.0;
	    break;
	case MBC_POSTDEC:
	    stk[sp++] = regs[arg];
	    if (vkind[arg] == 1) regs[arg].u.l = (zlong)((zulong)regs[arg].u.l - 1);
	    else regs[arg].u.d -= 1.0;
	    break;
	case MBC_C_ADD: {
	    mnumber rhs = stk[sp - 1], res;
	    if (regs[arg].type == MN_INTEGER && rhs.type == MN_INTEGER) {
		res.type = MN_INTEGER;
		res.u.l = (zlong)((zulong)regs[arg].u.l + (zulong)rhs.u.l);
	    } else {
		double a = (regs[arg].type == MN_INTEGER) ? (double)regs[arg].u.l : regs[arg].u.d;
		double b = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
		res.type = MN_FLOAT;
		res.u.d = a + b;
	    }
	    LVM_STORE_REG(arg, res);
	    stk[sp - 1] = regs[arg];
	    break;
	}
	case MBC_C_SUB: {
	    mnumber rhs = stk[sp - 1], res;
	    if (regs[arg].type == MN_INTEGER && rhs.type == MN_INTEGER) {
		res.type = MN_INTEGER;
		res.u.l = (zlong)((zulong)regs[arg].u.l - (zulong)rhs.u.l);
	    } else {
		double a = (regs[arg].type == MN_INTEGER) ? (double)regs[arg].u.l : regs[arg].u.d;
		double b = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
		res.type = MN_FLOAT;
		res.u.d = a - b;
	    }
	    LVM_STORE_REG(arg, res);
	    stk[sp - 1] = regs[arg];
	    break;
	}
	case MBC_C_MUL: {
	    mnumber rhs = stk[sp - 1], res;
	    if (regs[arg].type == MN_INTEGER && rhs.type == MN_INTEGER) {
		res.type = MN_INTEGER;
		res.u.l = (zlong)((zulong)regs[arg].u.l * (zulong)rhs.u.l);
	    } else {
		double a = (regs[arg].type == MN_INTEGER) ? (double)regs[arg].u.l : regs[arg].u.d;
		double b = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
		res.type = MN_FLOAT;
		res.u.d = a * b;
	    }
	    LVM_STORE_REG(arg, res);
	    stk[sp - 1] = regs[arg];
	    break;
	}
	case MBC_C_DIV: {
	    mnumber rhs = stk[sp - 1], res;
	    if (regs[arg].type == MN_INTEGER && rhs.type == MN_INTEGER) {
		if (rhs.u.l == 0) goto lm_divzero;
		res.type = MN_INTEGER;
		res.u.l = (rhs.u.l == -1) ? (zlong)(-(zulong)regs[arg].u.l) : (regs[arg].u.l / rhs.u.l);
	    } else {
		double a = (regs[arg].type == MN_INTEGER) ? (double)regs[arg].u.l : regs[arg].u.d;
		double b = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
		if (b == 0.0) goto lm_divzero;
		res.type = MN_FLOAT;
		res.u.d = a / b;
	    }
	    LVM_STORE_REG(arg, res);
	    stk[sp - 1] = regs[arg];
	    break;
	}
	case MBC_C_MOD: {
	    mnumber rhs = stk[sp - 1], res;
	    if (regs[arg].type == MN_INTEGER && rhs.type == MN_INTEGER) {
		if (rhs.u.l == 0) goto lm_divzero;
		res.type = MN_INTEGER;
		res.u.l = (rhs.u.l == -1) ? 0 : (regs[arg].u.l % rhs.u.l);
	    } else {
		double a = (regs[arg].type == MN_INTEGER) ? (double)regs[arg].u.l : regs[arg].u.d;
		double b = (rhs.type == MN_INTEGER) ? (double)rhs.u.l : rhs.u.d;
		if (b == 0.0) goto lm_divzero;
		res.type = MN_FLOAT;
		res.u.d = psh_fmod(a, b);
	    }
	    LVM_STORE_REG(arg, res);
	    stk[sp - 1] = regs[arg];
	    break;
	}
	case MBC_C_AND:
	case MBC_C_XOR:
	case MBC_C_OR:
	case MBC_C_SHL:
	case MBC_C_SHR: {
	    zlong a, b;
	    mnumber res;
	    if (!mbc_to_zlong_safe(regs[arg], &a) || !mbc_to_zlong_safe(stk[sp - 1], &b))
		goto lm_bail_err;
	    res.type = MN_INTEGER;
	    if (op == MBC_C_AND) res.u.l = a & b;
	    else if (op == MBC_C_XOR) res.u.l = a ^ b;
	    else if (op == MBC_C_OR) res.u.l = a | b;
	    else if (op == MBC_C_SHL) res.u.l = a << b;
	    else res.u.l = a >> b;
	    LVM_STORE_REG(arg, res);
	    stk[sp - 1] = regs[arg];
	    break;
	}
	case MBC_NEG:
	    if (stk[sp - 1].type == MN_INTEGER)
		stk[sp - 1].u.l = (zlong)(-(zulong)stk[sp - 1].u.l);
	    else
		stk[sp - 1].u.d = -stk[sp - 1].u.d;
	    break;
	case MBC_NOT: {
	    int tr;
	    if (!mbc_bop_truthy(stk[sp - 1], &tr))
		goto lm_bail_err;
	    stk[sp - 1].type = MN_INTEGER;
	    stk[sp - 1].u.l = !tr;
	    break;
	}
	case MBC_COMP: {
	    zlong a;
	    if (!mbc_to_zlong_safe(stk[sp - 1], &a))
		goto lm_bail_err;
	    stk[sp - 1].type = MN_INTEGER;
	    stk[sp - 1].u.l = ~a;
	    break;
	}
	case MBC_TOBOOL: {
	    int tr;
	    if (!mbc_bop_truthy(stk[sp - 1], &tr))
		goto lm_bail_err;
	    stk[sp - 1].type = MN_INTEGER;
	    stk[sp - 1].u.l = tr;
	    break;
	}
	case MBC_POP:
	    sp--;
	    break;
	case MBC_ADD: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		stk[sp - 1].u.l = (zlong)((zulong)a.u.l + (zulong)b.u.l);
	    } else {
		stk[sp - 1].type = MN_FLOAT;
		stk[sp - 1].u.d = ((a.type == MN_INTEGER) ? (double)a.u.l : a.u.d) +
				  ((b.type == MN_INTEGER) ? (double)b.u.l : b.u.d);
	    }
	    break;
	}
	case MBC_SUB: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		stk[sp - 1].u.l = (zlong)((zulong)a.u.l - (zulong)b.u.l);
	    } else {
		stk[sp - 1].type = MN_FLOAT;
		stk[sp - 1].u.d = ((a.type == MN_INTEGER) ? (double)a.u.l : a.u.d) -
				  ((b.type == MN_INTEGER) ? (double)b.u.l : b.u.d);
	    }
	    break;
	}
	case MBC_MUL: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		stk[sp - 1].u.l = (zlong)((zulong)a.u.l * (zulong)b.u.l);
	    } else {
		stk[sp - 1].type = MN_FLOAT;
		stk[sp - 1].u.d = ((a.type == MN_INTEGER) ? (double)a.u.l : a.u.d) *
				  ((b.type == MN_INTEGER) ? (double)b.u.l : b.u.d);
	    }
	    break;
	}
	case MBC_DIV: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		if (b.u.l == 0) goto lm_divzero;
		stk[sp - 1].u.l = (b.u.l == -1) ? (zlong)(-(zulong)a.u.l) : (a.u.l / b.u.l);
	    } else {
		double da = (a.type == MN_INTEGER) ? (double)a.u.l : a.u.d;
		double db = (b.type == MN_INTEGER) ? (double)b.u.l : b.u.d;
		if (db == 0.0) goto lm_divzero;
		stk[sp - 1].type = MN_FLOAT;
		stk[sp - 1].u.d = da / db;
	    }
	    break;
	}
	case MBC_MOD: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		if (b.u.l == 0) goto lm_divzero;
		stk[sp - 1].u.l = (b.u.l == -1) ? 0 : (a.u.l % b.u.l);
	    } else {
		double da = (a.type == MN_INTEGER) ? (double)a.u.l : a.u.d;
		double db = (b.type == MN_INTEGER) ? (double)b.u.l : b.u.d;
		if (db == 0.0) goto lm_divzero;
		stk[sp - 1].type = MN_FLOAT;
		stk[sp - 1].u.d = psh_fmod(da, db);
	    }
	    break;
	}
	case MBC_AND:
	case MBC_XOR:
	case MBC_OR:
	case MBC_SHL:
	case MBC_SHR: {
	    zlong a, b;
	    if (!mbc_to_zlong_safe(stk[sp - 2], &a) || !mbc_to_zlong_safe(stk[sp - 1], &b))
		goto lm_bail_err;
	    sp--;
	    stk[sp - 1].type = MN_INTEGER;
	    if (op == MBC_AND) stk[sp - 1].u.l = a & b;
	    else if (op == MBC_XOR) stk[sp - 1].u.l = a ^ b;
	    else if (op == MBC_OR) stk[sp - 1].u.l = a | b;
	    else if (op == MBC_SHL) stk[sp - 1].u.l = a << b;
	    else stk[sp - 1].u.l = a >> b;
	    break;
	}
	case MBC_LES:
	case MBC_LEQ:
	case MBC_GRE:
	case MBC_GEQ:
	case MBC_DEQ:
	case MBC_NEQ: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    int res;
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER) {
		if (op == MBC_LES) res = (a.u.l < b.u.l);
		else if (op == MBC_LEQ) res = (a.u.l <= b.u.l);
		else if (op == MBC_GRE) res = (a.u.l > b.u.l);
		else if (op == MBC_GEQ) res = (a.u.l >= b.u.l);
		else if (op == MBC_DEQ) res = (a.u.l == b.u.l);
		else res = (a.u.l != b.u.l);
	    } else {
		double da = (a.type == MN_INTEGER) ? (double)a.u.l : a.u.d;
		double db = (b.type == MN_INTEGER) ? (double)b.u.l : b.u.d;
		if (op == MBC_LES) res = (da < db);
		else if (op == MBC_LEQ) res = (da <= db);
		else if (op == MBC_GRE) res = (da > db);
		else if (op == MBC_GEQ) res = (da >= db);
		else if (op == MBC_DEQ) res = (da == db);
		else res = (da != db);
	    }
	    stk[sp - 1].type = MN_INTEGER;
	    stk[sp - 1].u.l = res;
	    break;
	}
	case MBC_DXOR: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    int ta, tb;
	    if (!mbc_bop_truthy(a, &ta) || !mbc_bop_truthy(b, &tb))
		goto lm_bail_err;
	    stk[sp - 1].type = MN_INTEGER;
	    stk[sp - 1].u.l = (ta != tb);
	    break;
	}
	case MBC_POWER: {
	    mnumber b = stk[--sp], a = stk[sp - 1];
	    if (a.type == MN_INTEGER && b.type == MN_INTEGER &&
		b.u.l >= 0 && b.u.l <= 62) {
		zlong exp = b.u.l;
		zulong res = 1, base = (zulong)a.u.l;
		while (exp > 0) {
		    if (exp & 1)
			res *= base;
		    exp >>= 1;
		    if (exp)
			base *= base;
		}
		stk[sp - 1].type = MN_INTEGER;
		stk[sp - 1].u.l = (zlong)res;
	    } else {
		double da = (a.type == MN_INTEGER) ? (double)a.u.l : a.u.d;
		double db = (b.type == MN_INTEGER) ? (double)b.u.l : b.u.d;
		if (db <= 0.0 && da == 0.0)
		    goto lm_divzero;
		if (da < 0.0 && (double)(zlong)db != db) {
		    LVM_FLUSH_REGS();
		    zerr("bad math expression: imaginary power");
		    errflag |= ERRFLAG_ERROR;
		    lastval = 1;
		    return 1;
		}
		stk[sp - 1].type = MN_FLOAT;
		stk[sp - 1].u.d = (db == 2.0) ? (da * da) : psh_pow(da, db);
	    }
	    break;
	}
	case MBC_CALL_FUNC: {
	    unsigned fid = arg >> 2;
	    int argc = (int)(arg & 3U);
	    MathFunc f = funcs[fid];
	    const char *fname = e->var_buf + e->var_off[fid];
	    mnumber res;
	    res = f->nfunc((char *)fname, argc, &stk[sp - argc], f->funcid);
	    if (errflag) {
		LVM_FLUSH_REGS();
		lastval = 1;
		return 1;
	    }
	    sp -= argc - 1;
	    stk[sp - 1] = res;
	    break;
	}
	case MBC_LOAD_ARR: {
	    struct psh_num_arr_view *av = &arr_views[arg];
	    zlong idx;
	    if (!mbc_to_zlong_safe(stk[sp - 1], &idx))
		goto lm_bail_err;
	    if (idx < 0)
		idx = (zlong)av->len + 1 + idx;
	    if (idx >= 1 && (size_t)idx <= av->len) {
		size_t pos = (size_t)(idx - 1);
		unsigned char tag = av->tags[pos];
		if (tag == 1 || tag == 2) {
		    stk[sp - 1] = av->vals[pos];
		} else if (tag == 0 && psh_num_arr_fill_elem(av, pos, &stk[sp - 1])) {
		    /* populated cache */
		} else {
		    unsigned ri;
		    mnumber mv;
		    LVM_FLUSH_REGS();
		    for (ri = 0; ri < nvars; ri++)
			if ((amask & (1U << ri)) && (wmask & (1U << ri)))
			    psh_num_arr_flush(arr_views[ri].pm);
		    mv = matheval((char *)av->arr[pos]);
		    if (errflag) {
			lastval = 1;
			return 1;
		    }
		    for (ri = 0; ri < nvars; ri++) {
			if ((wmask & (1U << ri)) && !(amask & (1U << ri))) {
			    if (vkind[ri] == 1) regs[ri].u.l = pms[ri]->u.val;
			    else regs[ri].u.d = pms[ri]->u.dval;
			} else if (amask & (1U << ri)) {
			    if (!psh_num_arr_acquire(pms[ri], &arr_views[ri]))
				return 0;
			}
		    }
		    stk[sp - 1] = mv;
		}
	    } else {
		stk[sp - 1].type = MN_INTEGER;
		stk[sp - 1].u.l = 0;
	    }
	    break;
	}
	case MBC_STORE_ARR: {
	    struct psh_num_arr_view *av = &arr_views[arg];
	    mnumber val = stk[--sp];
	    zlong idx;
	    if (!mbc_to_zlong_safe(stk[sp - 1], &idx))
		goto lm_bail_err;
	    if (idx < 0)
		idx = (zlong)av->len + 1 + idx;
	    if (idx >= 1 && (size_t)idx <= av->len) {
		size_t pos = (size_t)(idx - 1);
		av->vals[pos] = val;
		av->tags[pos] = 2;
		if (pos < *av->dirty_lo) *av->dirty_lo = pos;
		if (pos + 1 > *av->dirty_hi) *av->dirty_hi = pos + 1;
		stk[sp - 1] = val;
	    } else if (idx > 0 && psh_num_arr_write(av->pm, idx, val, NULL, NULL, NULL) &&
		       psh_num_arr_acquire(av->pm, av)) {
		stk[sp - 1] = val;
	    } else {
		LVM_FLUSH_REGS();
		zerr("%s: assignment to invalid subscript range", av->pm->node.nam);
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    break;
	}
	case MBC_PREINC_ARR:
	case MBC_PREDEC_ARR:
	case MBC_POSTINC_ARR:
	case MBC_POSTDEC_ARR: {
	    struct psh_num_arr_view *av = &arr_views[arg];
	    zlong idx;
	    mnumber cur, nv;
	    int is_inc = (op == MBC_PREINC_ARR || op == MBC_POSTINC_ARR);
	    if (!mbc_to_zlong_safe(stk[sp - 1], &idx))
		goto lm_bail_err;
	    if (idx < 0)
		idx = (zlong)av->len + 1 + idx;
	    if (idx >= 1 && (size_t)idx <= av->len) {
		size_t pos = (size_t)(idx - 1);
		unsigned char tag = av->tags[pos];
		if (tag == 1 || tag == 2) {
		    cur = av->vals[pos];
		} else if (tag == 0 && psh_num_arr_fill_elem(av, pos, &cur)) {
		    /* cached */
		} else {
		    unsigned ri;
		    LVM_FLUSH_REGS();
		    for (ri = 0; ri < nvars; ri++)
			if ((amask & (1U << ri)) && (wmask & (1U << ri)))
			    psh_num_arr_flush(arr_views[ri].pm);
		    cur = matheval((char *)av->arr[pos]);
		    if (errflag) {
			lastval = 1;
			return 1;
		    }
		    for (ri = 0; ri < nvars; ri++) {
			if ((wmask & (1U << ri)) && !(amask & (1U << ri))) {
			    if (vkind[ri] == 1) regs[ri].u.l = pms[ri]->u.val;
			    else regs[ri].u.d = pms[ri]->u.dval;
			} else if (amask & (1U << ri)) {
			    (void)psh_num_arr_acquire(pms[ri], &arr_views[ri]);
			}
		    }
		}
		nv = cur;
		if (nv.type == MN_INTEGER)
		    nv.u.l = is_inc ? (zlong)((zulong)nv.u.l + 1U) : (zlong)((zulong)nv.u.l - 1U);
		else
		    nv.u.d = is_inc ? (nv.u.d + 1.0) : (nv.u.d - 1.0);
		av->vals[pos] = nv;
		av->tags[pos] = 2;
		if (pos < *av->dirty_lo) *av->dirty_lo = pos;
		if (pos + 1 > *av->dirty_hi) *av->dirty_hi = pos + 1;
		stk[sp - 1] = (op == MBC_PREINC_ARR || op == MBC_PREDEC_ARR) ? nv : cur;
	    } else if (idx > 0) {
		cur.type = MN_INTEGER;
		cur.u.l = 0;
		nv.type = MN_INTEGER;
		nv.u.l = is_inc ? 1 : -1;
		if (!psh_num_arr_write(av->pm, idx, nv, NULL, NULL, NULL) ||
		    !psh_num_arr_acquire(av->pm, av)) {
		    LVM_FLUSH_REGS();
		    zerr("%s: assignment to invalid subscript range", av->pm->node.nam);
		    errflag |= ERRFLAG_ERROR;
		    lastval = 1;
		    return 1;
		}
		stk[sp - 1] = (op == MBC_PREINC_ARR || op == MBC_PREDEC_ARR) ? nv : cur;
	    } else {
		LVM_FLUSH_REGS();
		zerr("%s: assignment to invalid subscript range", av->pm->node.nam);
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    break;
	}
	case MBC_C_ADD_ARR:
	case MBC_C_SUB_ARR:
	case MBC_C_MUL_ARR:
	case MBC_C_DIV_ARR:
	case MBC_C_MOD_ARR: {
	    struct psh_num_arr_view *av = &arr_views[arg];
	    mnumber rhs = stk[--sp], cur, res;
	    zlong idx;
	    if (!mbc_to_zlong_safe(stk[sp - 1], &idx))
		goto lm_bail_err;
	    if (idx < 0)
		idx = (zlong)av->len + 1 + idx;
	    if (idx >= 1 && (size_t)idx <= av->len) {
		size_t pos = (size_t)(idx - 1);
		unsigned char tag = av->tags[pos];
		if (tag == 1 || tag == 2) {
		    cur = av->vals[pos];
		} else if (tag == 0 && psh_num_arr_fill_elem(av, pos, &cur)) {
		    /* cached */
		} else {
		    unsigned ri;
		    LVM_FLUSH_REGS();
		    for (ri = 0; ri < nvars; ri++)
			if ((amask & (1U << ri)) && (wmask & (1U << ri)))
			    psh_num_arr_flush(arr_views[ri].pm);
		    cur = matheval((char *)av->arr[pos]);
		    if (errflag) {
			lastval = 1;
			return 1;
		    }
		    for (ri = 0; ri < nvars; ri++) {
			if ((wmask & (1U << ri)) && !(amask & (1U << ri))) {
			    if (vkind[ri] == 1) regs[ri].u.l = pms[ri]->u.val;
			    else regs[ri].u.d = pms[ri]->u.dval;
			} else if (amask & (1U << ri)) {
			    (void)psh_num_arr_acquire(pms[ri], &arr_views[ri]);
			}
		    }
		}
	    } else if (idx > 0) {
		cur.type = MN_INTEGER;
		cur.u.l = 0;
	    } else {
		LVM_FLUSH_REGS();
		zerr("%s: assignment to invalid subscript range", av->pm->node.nam);
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    if (cur.type == MN_INTEGER && rhs.type == MN_INTEGER) {
		res.type = MN_INTEGER;
		if (op == MBC_C_ADD_ARR)
		    res.u.l = (zlong)((zulong)cur.u.l + (zulong)rhs.u.l);
		else if (op == MBC_C_SUB_ARR)
		    res.u.l = (zlong)((zulong)cur.u.l - (zulong)rhs.u.l);
		else if (op == MBC_C_MUL_ARR)
		    res.u.l = (zlong)((zulong)cur.u.l * (zulong)rhs.u.l);
		else if (op == MBC_C_DIV_ARR) {
		    if (rhs.u.l == 0) goto lm_divzero;
		    res.u.l = (rhs.u.l == -1) ? (zlong)(-(zulong)cur.u.l) : (cur.u.l / rhs.u.l);
		} else {
		    if (rhs.u.l == 0) goto lm_divzero;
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
		    if (db == 0.0) goto lm_divzero;
		    res.u.d = da / db;
		} else {
		    if (db == 0.0) goto lm_divzero;
		    res.u.d = psh_fmod(da, db);
		}
	    }
	    if (idx >= 1 && (size_t)idx <= av->len) {
		size_t pos = (size_t)(idx - 1);
		av->vals[pos] = res;
		av->tags[pos] = 2;
		if (pos < *av->dirty_lo) *av->dirty_lo = pos;
		if (pos + 1 > *av->dirty_hi) *av->dirty_hi = pos + 1;
	    } else if (!psh_num_arr_write(av->pm, idx, res, NULL, NULL, NULL) ||
		       !psh_num_arr_acquire(av->pm, av)) {
		LVM_FLUSH_REGS();
		zerr("%s: assignment to invalid subscript range", av->pm->node.nam);
		errflag |= ERRFLAG_ERROR;
		lastval = 1;
		return 1;
	    }
	    stk[sp - 1] = res;
	    break;
	}
	case MBC_JZ_KEEP: {
	    int tr;
	    if (!mbc_bop_truthy(stk[sp - 1], &tr))
		goto lm_bail_err;
	    if (!tr) {
		stk[sp - 1].type = MN_INTEGER;
		stk[sp - 1].u.l = 0;
		ip = ops + arg;
	    } else {
		sp--;
	    }
	    break;
	}
	case MBC_JNZ_ONE: {
	    int tr;
	    if (!mbc_bop_truthy(stk[sp - 1], &tr))
		goto lm_bail_err;
	    if (tr) {
		stk[sp - 1].type = MN_INTEGER;
		stk[sp - 1].u.l = 1;
		ip = ops + arg;
	    } else {
		sp--;
	    }
	    break;
	}
	case MBC_JZ_POP: {
	    mnumber v = stk[--sp];
	    int tr = (v.type == MN_INTEGER) ? (v.u.l != 0) : (v.u.d != 0.0);
	    if (!tr)
		ip = ops + arg;
	    break;
	}
	case LVM_JNZ_POP: {
	    mnumber v = stk[--sp];
	    int tr = (v.type == MN_INTEGER) ? (v.u.l != 0) : (v.u.d != 0.0);
	    if (tr)
		ip = ops + arg;
	    break;
	}
	case MBC_JMP: {
	    const unsigned short *target = ops + arg;
	    if (target <= ip && __builtin_expect((++tick & 8191U) == 0, 0)) {
		if (errflag || breaks || retflag) {
		    LVM_FLUSH_REGS();
		    if (breaks)
			breaks--;
		    lastval = errflag ? 1 : last_status;
		    return 1;
		}
	    }
	    ip = target;
	    break;
	}
	case LVM_SET_STATUS: {
	    mnumber v = stk[--sp];
	    int tr = (v.type == MN_INTEGER) ? (v.u.l != 0) : (v.u.d != 0.0);
	    last_status = tr ? 0 : 1;
	    break;
	}
	case LVM_SET_LIT_STATUS:
	    last_status = (int)arg;
	    break;
	default:
	    return 0;
	}
    }

lm_divzero:
    LVM_FLUSH_REGS();
    zerr("division by zero");
    errflag |= ERRFLAG_ERROR;
    lastval = 1;
    return 1;

lm_bail_err:
    LVM_FLUSH_REGS();
    zerr("integer expected");
    errflag |= ERRFLAG_ERROR;
    lastval = 1;
    return 1;
#undef LVM_FLUSH_REGS
#undef LVM_STORE_REG
}

static inline int
psh_lvm_dispatch(struct psh_lvm_entry *e)
{
    if (e->h.flags & MBC_F_MIXED)
	return psh_lvm_run_mixed(e);
    {
	int rc = psh_lvm_run_int(e);
	if (rc < 0)
	    return psh_lvm_run_mixed(e);
	return rc;
    }
}

static struct psh_lvm_entry *
psh_lvm_lookup_or_slot(Wordcode site, int *hit_out)
{
    size_t idx;
    struct psh_lvm_entry *e;
    unsigned char cprec = isset(CPRECEDENCES) ? 1 : 0;

    if (!psh_lvm_cache) {
	psh_lvm_cache = (struct psh_lvm_entry *)
	    psh_lazy_calloc(PSH_LVM_SLOTS, sizeof(*psh_lvm_cache));
	if (!psh_lvm_cache)
	    return NULL;
    }
    idx = (((uintptr_t)site >> 2) ^ ((uintptr_t)site >> 9)) & (PSH_LVM_SLOTS - 1);
    e = &psh_lvm_cache[idx];
    if (e->site == site && e->eprog_gen == psh_eprog_gen &&
	e->cmdtab_gen == psh_cmdtab_gen && e->h.cprec == cprec &&
	e->h.valid != 0) {
	*hit_out = 1;
	return e;
    }
    *hit_out = 0;
    memset(&e->h, 0, sizeof(e->h));
    e->site = site;
    e->eprog_gen = psh_eprog_gen;
    e->cmdtab_gen = psh_cmdtab_gen;
    e->h.cprec = cprec;
    e->jit_int_fn = NULL;
    e->jit_mixed_fn = NULL;
    e->jit_vkind_sig = 0;
    e->jit_int_state = 0;
    e->jit_mixed_state = 0;
    return e;
}

static void
psh_lvm_init_builder(struct psh_lvm_builder *b, struct psh_lvm_entry *e)
{
    memset(b, 0, sizeof(*b));
    b->vw.h = &e->h;
    b->vw.src = NULL;
    b->vw.var_buf = e->var_buf;
    b->vw.var_off = e->var_off;
    b->vw.var_hash = e->var_hash;
    b->vw.consts = e->consts;
    b->vw.ops = e->ops;
    b->vw.max_vars = PSH_LVM_MAX_VARS;
    b->vw.max_varbuf = PSH_LVM_MAX_VARBUF;
    b->vw.max_consts = PSH_LVM_MAX_CONSTS;
    b->vw.max_ops = PSH_LVM_MAX_OPS;
    b->ptab = isset(CPRECEDENCES) ? c_prec : z_prec;
}

/**/
int
psh_exec_for_lvm(Eprog prog, Wordcode loop_pc, Wordcode end_pc,
		 const char *cond, const char *advance)
{
    int hit = 0;
    struct psh_lvm_entry heap_entry;
    struct psh_lvm_entry *e;

    if (!prog || !isset(EXECOPT) ||
	isset(XTRACE) || isset(VERBOSE) || isset(ERREXIT) || isset(ERRRETURN) ||
	isset(KSHARRAYS) || isset(OCTALZEROES) || isset(FORCEFLOAT) ||
	nsigtrapped || paramtab != realparamtab)
	return 0;

    if (prog->flags & EF_HEAP) {
	memset(&heap_entry, 0, sizeof(heap_entry));
	e = &heap_entry;
	hit = 0;
    } else {
	e = psh_lvm_lookup_or_slot(loop_pc, &hit);
	if (!e)
	    return 0;
    }
    if (!hit) {
	struct psh_lvm_builder b;
	int cond_lbl, jz_idx = -1, adv_lbl, exit_lbl, k;
	struct psh_lvm_loop_frame *fr;

	psh_lvm_init_builder(&b, e);
	fr = &b.frames[b.depth++];
	fr->n_breaks = 0;
	fr->n_conts = 0;

	cond_lbl = (int)b.vw.h->nops;
	while (cond && iblank(*cond)) cond++;
	if (cond && *cond) {
	    if (psh_lvm_compile_expr(&b, cond))
		jz_idx = psh_lvm_emit(&b, MBC_JZ_POP, 0);
	}
	if (!b.failed)
	    psh_lvm_compile_list(&b, prog, loop_pc, end_pc);
	adv_lbl = (int)b.vw.h->nops;
	while (advance && iblank(*advance)) advance++;
	if (!b.failed && advance && *advance) {
	    if (psh_lvm_compile_expr(&b, advance))
		psh_lvm_emit(&b, MBC_POP, 0);
	}
	if (!b.failed) {
	    psh_lvm_emit(&b, MBC_JMP, (unsigned)cond_lbl);
	    exit_lbl = (int)b.vw.h->nops;
	    if (jz_idx >= 0)
		psh_lvm_patch(&b, jz_idx, exit_lbl);
	    for (k = 0; k < fr->n_conts; k++)
		psh_lvm_patch(&b, fr->cont_patches[k], adv_lbl);
	    for (k = 0; k < fr->n_breaks; k++)
		psh_lvm_patch(&b, fr->break_patches[k], exit_lbl);
	    psh_lvm_emit(&b, MBC_HALT, 0);
	}
	e->h.valid = b.failed ? 2 : 1;
    }
    if (e->h.valid != 1)
	return 0;
    return psh_lvm_dispatch(e);
}

/**/
int
psh_exec_while_lvm(Eprog prog, Wordcode loop_pc, Wordcode end_pc, int isuntil)
{
    int hit = 0;
    struct psh_lvm_entry heap_entry;
    struct psh_lvm_entry *e;

    if (!prog || !isset(EXECOPT) ||
	isset(XTRACE) || isset(VERBOSE) || isset(ERREXIT) || isset(ERRRETURN) ||
	isset(KSHARRAYS) || isset(OCTALZEROES) || isset(FORCEFLOAT) ||
	nsigtrapped || paramtab != realparamtab)
	return 0;

    if (prog->flags & EF_HEAP) {
	memset(&heap_entry, 0, sizeof(heap_entry));
	e = &heap_entry;
	hit = 0;
    } else {
	e = psh_lvm_lookup_or_slot(loop_pc, &hit);
	if (!e)
	    return 0;
    }
    if (!hit) {
	struct psh_lvm_builder b;
	Wordcode cp = loop_pc;
	wordcode lc = *cp++;
	int ltype, cond_lbl, j_exit = -1, exit_lbl, k;
	Wordcode body_pc = NULL;
	struct psh_lvm_loop_frame *fr;

	psh_lvm_init_builder(&b, e);
	if (wc_code(lc) != WC_LIST) {
	    e->h.valid = 2;
	    return 0;
	}
	ltype = WC_LIST_TYPE(lc);
	if (!(ltype & Z_END) || (ltype & (Z_TIMED | Z_ASYNC | Z_DISOWN))) {
	    e->h.valid = 2;
	    return 0;
	}

	fr = &b.frames[b.depth++];
	fr->n_breaks = 0;
	fr->n_conts = 0;

	cond_lbl = (int)b.vw.h->nops;
	if (ltype & Z_SIMPLE) {
	    body_pc = cp + WC_LIST_SKIP(lc);
	    cp++; /* skip lineno */
	    psh_lvm_compile_cmd(&b, prog, cp, 1);
	} else {
	    wordcode sc = *cp++;
	    if (wc_code(sc) != WC_SUBLIST ||
		WC_SUBLIST_TYPE(sc) != WC_SUBLIST_END ||
		(WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_NOT)) {
		b.failed = 1;
	    } else {
		body_pc = cp + WC_SUBLIST_SKIP(sc);
		if (WC_SUBLIST_FLAGS(sc) & WC_SUBLIST_SIMPLE) {
		    cp++; /* skip lineno */
		    psh_lvm_compile_cmd(&b, prog, cp, 1);
		} else {
		    wordcode pcode = *cp++;
		    if (wc_code(pcode) != WC_PIPE ||
			WC_PIPE_TYPE(pcode) != WC_PIPE_END)
			b.failed = 1;
		    else
			psh_lvm_compile_cmd(&b, prog, cp, 1);
		}
	    }
	}
	if (!b.failed) {
	    j_exit = psh_lvm_emit(&b, isuntil ? LVM_JNZ_POP : MBC_JZ_POP, 0);
	    psh_lvm_compile_list(&b, prog, body_pc, end_pc);
	}
	if (!b.failed) {
	    psh_lvm_emit(&b, MBC_JMP, (unsigned)cond_lbl);
	    exit_lbl = (int)b.vw.h->nops;
	    psh_lvm_patch(&b, j_exit, exit_lbl);
	    for (k = 0; k < fr->n_conts; k++)
		psh_lvm_patch(&b, fr->cont_patches[k], cond_lbl);
	    for (k = 0; k < fr->n_breaks; k++)
		psh_lvm_patch(&b, fr->break_patches[k], exit_lbl);
	    psh_lvm_emit(&b, MBC_HALT, 0);
	}
	e->h.valid = b.failed ? 2 : 1;
    }
    if (e->h.valid != 1)
	return 0;
    return psh_lvm_dispatch(e);
}
