/*
 * psh_fjit.h - Whole-Function Super-IR + Native x86-64 W^X JIT for psh
 *
 * Compiles hot Zsh shell functions (control flow, unboxed locals, int/float
 * arithmetic, shadow numeric arrays, SSO strings, char-view arrays, templates,
 * associative arrays, direct JIT-to-JIT calls, and sound cold-branch bridges)
 * to native x86-64 machine code under strict W^X and CET/IBT discipline.
 */

#ifndef PSH_FJIT_H
#define PSH_FJIT_H

extern int psh_fjit_try_call_wc(Shfunc shf, Eprog prog, Wordcode cmdpc,
				int argc, int *ret_out);
extern int psh_fjit_try_call_list(Shfunc shf, LinkList args, int *ret_out);
extern void psh_fjit_invalidate(void);

#endif /* PSH_FJIT_H */
