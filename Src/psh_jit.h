/*
 * psh_jit.h - Native x86-64 W^X JIT compiler interfaces for psh
 *
 * Strictly libc-only, W^X compliant (mmap RW -> mprotect RX), CET/IBT ready
 * (endbr64 entry prologues), and guarded by PSH_NO_JIT runtime kill switch.
 */

#ifndef PSH_JIT_H
#define PSH_JIT_H

#if defined(__x86_64__) && defined(__linux__)
# define PSH_HAVE_X64_JIT 1
#else
# define PSH_HAVE_X64_JIT 0
#endif

/* Shared bytecode opcodes for Math Bytecode VM, Phase E2 LVM, and JIT */
enum {
    MBC_HALT = 0,
    MBC_PUSH_CONST = 1,
    MBC_PUSH_FCONST,
    MBC_LOAD_VAR,
    MBC_STORE_VAR,
    MBC_PREINC,
    MBC_PREDEC,
    MBC_POSTINC,
    MBC_POSTDEC,
    MBC_C_ADD,
    MBC_C_SUB,
    MBC_C_MUL,
    MBC_C_DIV,
    MBC_C_MOD,
    MBC_C_AND,
    MBC_C_XOR,
    MBC_C_OR,
    MBC_C_SHL,
    MBC_C_SHR,
    MBC_NEG,
    MBC_NOT,
    MBC_COMP,
    MBC_TOBOOL,
    MBC_POP,
    MBC_ADD,
    MBC_SUB,
    MBC_MUL,
    MBC_DIV,
    MBC_MOD,
    MBC_AND,
    MBC_XOR,
    MBC_OR,
    MBC_SHL,
    MBC_SHR,
    MBC_LES,
    MBC_LEQ,
    MBC_GRE,
    MBC_GEQ,
    MBC_DEQ,
    MBC_NEQ,
    MBC_DXOR,
    MBC_POWER,
    MBC_JZ_KEEP,
    MBC_JNZ_ONE,
    MBC_JZ_POP,
    MBC_JMP,
    MBC_LOAD_ARR,
    MBC_CALL_FUNC,
    MBC_STORE_ARR,
    MBC_PREINC_ARR,
    MBC_PREDEC_ARR,
    MBC_POSTINC_ARR,
    MBC_POSTDEC_ARR,
    MBC_C_ADD_ARR,
    MBC_C_SUB_ARR,
    MBC_C_MUL_ARR,
    MBC_C_DIV_ARR,
    MBC_C_MOD_ARR,
    LVM_SET_STATUS,
    LVM_SET_LIT_STATUS,
    LVM_JNZ_POP
};

union mbc_const {
    zlong l;
    double d;
};

/* Return codes from JIT-compiled LVM functions */
enum {
    PSH_JIT_RET_OK       = 0,
    PSH_JIT_RET_DIVZERO  = 1,
    PSH_JIT_RET_INTR     = 2,
    PSH_JIT_RET_INT_EXP  = 3,
    PSH_JIT_RET_IMAG_POW = 4,
    PSH_JIT_RET_BAD_SUB  = 5,
    PSH_JIT_RET_ERRFLAG  = 6,
    PSH_JIT_RET_FALLBACK = 7
};

struct psh_jit_lvm_spec {
    const unsigned short *ops;
    unsigned nops;
    const union mbc_const *consts;
    unsigned const_fmask;
    unsigned nvars;
    unsigned write_mask;
    unsigned arr_mask;
    unsigned func_mask;
    const unsigned char *vkind; /* NULL for pure-int; [0..nvars-1] for mixed */
    const char *var_buf;
    const unsigned char *var_off;
    MathFunc *funcs;
};

struct psh_jit_mixed_ctx {
    mnumber *regs;
    unsigned char *vkind;
    Param *pms;
    struct psh_num_arr_view *arr_views;
    MathFunc *funcs;
    const char *var_buf;
    const unsigned char *var_off;
    unsigned nvars;
    unsigned write_mask;
    unsigned arr_mask;
    int last_status;
    const char *err_name;
};

typedef int (*psh_jit_lvm_int_fn)(zlong *regs, int *status_out);
typedef int (*psh_jit_lvm_mixed_fn)(struct psh_jit_mixed_ctx *ctx);

extern psh_jit_lvm_int_fn psh_jit_compile_lvm_int(const struct psh_jit_lvm_spec *spec);
extern psh_jit_lvm_mixed_fn psh_jit_compile_lvm_mixed(const struct psh_jit_lvm_spec *spec);
extern int psh_jit_is_enabled_ext(void);
extern void *psh_jit_publish_code(const unsigned char *code, size_t len);

#endif /* PSH_JIT_H */
