# Round 128: Fast `WC_TYPESET` `local [-i|-a|-A]` Executor

## Goal
Phase B3 of `Perf/roadmap-post-rc7.md`: bypass `Asgment` list allocation,
`execbuiltin()` option-struct initialization (`memset(ops)`), `bin_typeset()`
dispatch, `isident()` re-validation, redundant hash lookups, and throwaway
empty-string allocations for common `local`, `local -i`, `local -a`, and
`local -A` declarations inside functions.

## Changes
- `Src/params.c`:
  - Added `psh_fast_local_check()` and `psh_fast_local_commit_{scalar,int,array,hash}()`.
  - Brand-new or shadowing plain locals pop directly from `param_pool`, set
    `pm->level = locallevel` before `addhashnode2(realparamtab, ...)`, and
    publish both the parameter node and scope-tracking bucket mark in a single
    hash-table operation (eliminating `removenode`, `psh_scope_setlevel`, and
    `assignsparam` re-lookups).
  - Empty scalars (`local x` / `local x=""`) and empty arrays (`local -a a=()`)
    leave `pm->u.str = NULL` / `pm->u.arr = NULL` (avoiding `malloc`/`free`
    churn while preserving exact `strgetfn`/`arrgetfn`/`typeset -p` semantics).
  - Same-level plain locals with matching types update values in place via
    `strsetfn()` / `arrsetfn()` / `hashsetfn()` / direct `oldpm->u.val`
    (preserving scalar cursor invalidation and `lastbase` propagation).
- `Src/exec.c`:
  - Extended `struct psh_cmd_ic` with `local_mode` (`1..4`), populated once
    per permanent wordcode site via cold `psh_classify_fast_local()` (validating
    plain ASCII identifiers, distinct names, and matching assignment kinds).
  - Added `noinline psh_exec_fast_local()` with a three-pass protocol:
    1. Pre-check all names before any RHS evaluation (falling back cleanly to
       `bin_typeset` for specials/tied/exported/readonly/same-level-print cases
       without double-executing side effects).
    2. Evaluate all RHS values first (preserving Zsh's `local a=$b b=$a`
       evaluation order), using `psh_parse_zlong_literal()` to bypass
       `mathevali()` on decimal integers while preserving `OCTALZEROES`/radix
       `lastbase` via fallback.
    3. Commit all locals (re-checking `oldpm` if any RHS had tokens that could
       mutate globals) and set `$_`.

## Binary Footprint (`size`)
- `r127`: `.text = 916,376 B`, `.data = 25,752 B`, `.bss = 88,736 B`
- `r128`: `.text = 924,473 B` (+8,097 B), `.data = 25,752 B`, `.bss = 88,736 B` (+0 B)

## Customer & Application Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All 19 workloads produced **identical final state hashes**.

| Workload | `r127` (ms) | `r128` (ms) | `r128` vs `r127` | Cumulative vs `r125` |
|---|---:|---:|---:|---:|
| `zcoder.zsh/coder-paste` | 28.285 | **25.449** | **1.11×** | **2.27×** |
| `zjson-object` | 67.517 | **63.839** | **1.06×** | **1.78×** |
| `zjson-array` | 31.293 | **29.763** | **1.05×** | **1.78×** |
| `zjson-encode-object` | 119.046 | **113.312** | **1.05×** | **1.51×** |
| `zjson-encode-array` | 97.972 | **93.435** | **1.05×** | **1.51×** |
| `zjson` | 28.704 | **27.546** | **1.04×** | **1.79×** |
| `zchat.zsh/chat-paste` | 52.483 | **50.380** | **1.04×** | **2.05×** |
| `zfetch/fetch-encode` | 4.138 | **3.992** | **1.04×** | **1.68×** |
| `zchat.zsh/chat-layout` | 3.971 | **3.863** | **1.03×** | **1.03×** |
| `zcoder.zsh/coder-skill-fold` | 5.985 | **5.882** | **1.02×** | **1.39×** |
| `zcoder.zsh/coder-layout` | 3.877 | **3.851** | **1.01×** | **1.03×** |
| `endgame/endgame-world` | 11.926 | **11.839** | **1.01×** | 0.99× |
| `zcoder.zsh/coder-wide-layout` | 24.333 | **24.227** | **1.00×** | **1.39×** |
| `zchat.zsh/chat-wide-layout` | 24.163 | 24.361 | 0.99× | **1.39×** |
| `z3dfx.mario/mario-race` | 11.307 | 11.433 | 0.99× | **1.08×** |
| `z3dfx.drawing/drawing-binning` | 7.142 | 7.244 | 0.99× | 0.99× |
| `z3dfx/shooter-step` | 5.749 | 5.936 | 0.97× | **1.24×** |

## Verification
- **Differential check (scalars, ints, octal/hex/expr, arrays, key-value arrays, hashes, shadowing, re-declaration, `local a=$b b=$a`, `local PATH=...`, `typeset -p`, `$_`):** exact match against pristine Zsh 5.9.2.
- **Valgrind Memcheck (`Perf/compiler-training.zsh`):** 0 errors.
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Upstream Zsh tests (`B02typeset`, `A06assign`, `C04funcdef`, `D04parameter`):** 4/4 passed, 0 failures.
