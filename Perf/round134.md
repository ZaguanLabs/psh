# Round 134 — No-Fork Pure-Builtin Command Substitution (`$(emulate)`, `$(pwd)`, `$(echo)`, `$(print)`, `$(printf)`)

## Changes
- `Src/builtin.c`:
  - Exported `FILE *psh_print_capture_fout` and wired `default_fout` in `bin_print()` so stdout output can be redirected to an in-memory `open_memstream()` without mutating process `stdout` or calling `fflush()` before `fclose()`.
- `Src/exec.c`:
  - Added `psh_build_cmdsubst_list()` matching `readoutput_sized()` trailing-newline stripping, `Nularg` handling, `spacesplit()`, and `GLOBSUBST`.
  - Added `psh_word_is_pure_read()` and `psh_print_args_pure()` to verify statically and post-expansion that a single simple command (`WC_LIST(Z_END)` -> `WC_SUBLIST(0, END)` -> `WC_PIPE(END)` -> `WC_SIMPLE`) has zero redirections, zero assignments, zero function shadowing, enabled standard builtin handler, zero globbing/wildcards, zero `RANDOM`/`ZSH_SUBSHELL`/special parameter reads, zero `NOUNSET` failures, zero `-v`/`-u`/`-p`/`-z`/`-s`/`-S`/`-P` side-effecting options, and strictly literal numeric operands for `printf` numeric specifiers (preventing `matheval` assignment leaks like `$(printf '%d' 'x=99')`).
  - Added `noinline psh_try_nofork_getoutput()` called from `getoutput()` right after `$(< word)` for `$(emulate)` (0 args), `$(pwd [-L|-P|-r])`, and `$(echo/print/printf ...)` via `open_memstream()` + `execbuiltin()`.

## Verification
- `strace -f -e trace=clone,clone3,fork,vfork`: **0 forks** across 120 command substitutions (`20×` each of `$(emulate)`, `$(pwd)`, `$(pwd -P)`, `$(print -r -- "$x")`, `$(printf "%04x:%s" $n "$x")`, `$(echo -n "$x")`).
- Exhaustive differential + Valgrind Memcheck (31 lines covering zsh/sh/ksh/csh emulation, `$(emulate ksh)` isolation, `pwd -L/-P/-r`, `echo`/`print`/`printf` options, UTF-8/NUL bytes, multi-newline stripping, `$(printf '%d' 'sv=99')`/`$(print -v sv hacked)`/`$(echo ${sv2:=88})`/`$(echo $((sv++)))`/`$(echo $ZSH_SUBSHELL)` isolation, function shadowing, `$_` preservation, `SHWORDSPLIT`, `BSDECHO`, `NOUNSET`, `typeset -F 4`): **exact match vs pristine Zsh 5.9.2, 0 Valgrind errors**.
- `Perf/check-convfloat-loaders.py`: **7/7 matched**.
- `Packaging/check-ohmyzsh.py`: **24/24 Oh My Zsh interactive sessions matched**; source files unchanged.
- Upstream Zsh tests (`A04redirect`, `B03print`, `D04parameter`): **3/3 passed**.

## Benchmarks (CPU 13, median of 5, identical outputs & flat RSS)

### Pure-Builtin Command Substitution
| Workload | Pristine Zsh 5.9.2 | `r133` | `r134` | vs `r133` | vs Zsh 5.9.2 |
|---|---:|---:|---:|---:|---:|
| `1000× $(emulate)` | 136.34 ms (3620 KiB) | 129.10 ms (3532 KiB) | **1.90 ms** (3676 KiB) | **67.9×** | **71.8×** |
| `1000× $(pwd)` | 138.52 ms (3624 KiB) | 130.37 ms (3656 KiB) | **1.93 ms** (3452 KiB) | **67.5×** | **71.8×** |
| `1000× $(print -r -- "$x")` | 143.01 ms (3604 KiB) | 132.41 ms (3356 KiB) | **2.76 ms** (3512 KiB) | **48.0×** | **51.8×** |
| `1000× $(printf '%04x:%s')` | 149.03 ms (3576 KiB) | 146.15 ms (3644 KiB) | **3.21 ms** (3644 KiB) | **45.5×** | **46.4×** |
| `1000× $(echo -n "$x")` | 141.85 ms (3680 KiB) | 131.52 ms (3376 KiB) | **2.87 ms** (3376 KiB) | **45.8×** | **49.4×** |

### Customer Suite Non-Regression (`r133` vs `r134`)
- All 14 customer workloads matched identical state hashes at `0.98×–1.01×` (`drawing-binning` `4.007 → 4.007 ms`, `endgame-world` `11.170 → 11.122 ms`, `mario-race` `9.102 → 9.023 ms`, `shooter-step` `5.120 → 5.107 ms`).

## Binary Size (`size`, unstripped `-O2 -g`)
- `r133`: `.text = 948,281 B`, `.data = 25,752 B`, `.bss = 88,960 B`
- `r134`: `.text = 951,206 B` (`+2,925 B`), `.data = 25,752 B`, `.bss = 88,960 B` (`+0 B`)
