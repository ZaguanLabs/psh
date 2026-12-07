# Round 131: Math Bytecode VM Array Subscripts, Builtin Math Functions & Atomic Rollback

## Goal
Phase C2 of `Perf/roadmap-post-rc7.md`: eliminate Math VM bailouts on array
subscript reads (`arr[expr]`), builtin math functions (`abs`, `int`, `sin`,
`cos`, `sqrt`, `atan2`, etc.), and multi-write expressions containing branches
or division (`?:`, `/`), plus skip unnecessary `singsub()` in `arithsubst()`
and redundant `setlocale(LC_NUMERIC, "POSIX")` when `LC_NUMERIC` is already
`C`/`POSIX`.

## Changes
- `Src/params.c`:
  - Added `psh_math_array_elem()` providing O(1) prefix-cached 1-based
    `PM_ARRAY` element lookup (reusing `array_length_ge()`) for the Math VM.
  - Skipped redundant `dupstring` + `setlocale(LC_NUMERIC, "POSIX")` +
    restore in `convfloat()` when `setlocale(LC_NUMERIC, NULL)` is already
    `"C"` or `"POSIX"` (preserving full `LC_GLOBAL_LOCALE` / `sprintf`
    native printf-hook compatibility).
- `Src/subst.c`:
  - Skipped `singsub(&a)` in `arithsubst()` when the `$((...))` expression
    contains only pure ASCII non-token bytes.
- `Src/math.c`:
  - Allowed `[` and `]` in `mbc_bad_char[]` and widened `mbc_hdr.flags` to
    `unsigned short` with `arr_mask` and `func_mask`.
  - Extended `mbc_next()` and `mbc_parse_expr()` to compile array subscript
    reads (`MBC_LOAD_ARR`) and 1–3 argument builtin math function calls
    (`MBC_CALL_FUNC`, executing non-user C `MathFunc->nfunc` directly inside
    `mbc_exec_vm_mixed()`).
  - Added atomic `orig_vals` / `orig_nums` write-target rollback buffers in
    `mbc_exec_vm()` and `mbc_exec_vm_mixed()`, removing the `MBC_F_HAS_DIV |
    MBC_F_HAS_BRANCH` rejection for multi-write expressions and enabling
    seamless promotion from pure-integer VM to mixed int/float VM when an
    array element holds a float.

## Binary Footprint (`size`)
- `r130`: `.text = 933,953 B`, `.data = 25,752 B`, `.bss = 88,928 B`
- `r131`: `.text = 938,411 B` (+4,458 B), `.data = 25,752 B`, `.bss = 88,928 B` (+0 B)

## Customer Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All workloads produced **identical final state hashes**. (A brief host clock
dip occurred midway through the forward run; both forward and clean reverse
ratios agree on every target workload.)

| Workload | `r130` (ms) | `r131` (ms) | Forward | Reverse (`r130/r131`) |
|---|---:|---:|---:|---:|
| `z3dfx.drawing/drawing-binning` | 7.124 | **4.699** | **1.51×** | **1.52×** |
| `z3dfx.mario/mario-race` | 11.316 | **9.097** | **1.25×** | **1.24×** |
| `z3dfx.grok/shooter-step` | 5.452 | **5.117** | **1.06×** | **1.07×** |
| `z3dfx/shooter-step` | 5.455 | **5.150** | **1.07×** | **1.06×** |
| `z3dfx.agy/shooter-step` | 5.477 | **5.153** | **1.07×** | **1.06×** |

## Verification
- **Differential check (12-var `drawing-binning` bounding-box & tiling, `abs`/`int`/`sqrt`/`atan2`, float arrays, out-of-bounds, `KSHARRAYS`, associative arrays, atomic div-by-zero rollback):** exact match against pristine Zsh 5.9.2.
- **Valgrind Memcheck (`Perf/compiler-training.zsh`):** 0 errors.
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Upstream Zsh tests (`C01arith`, `V03mathfunc`, `Z02zmathfunc`, `D04parameter`):** 4/4 passed, 0 failures.
