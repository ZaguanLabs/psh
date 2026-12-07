# Round 136 — Single-Pass Double-Quoted Template Interpolation, `$arr[var±const]`, Fast `arithsubst`, and `execcase` Short-String Fix

## Changes
- `Src/subst.c`:
  - Upgraded `try_simple_paramsubst()` from `subst_parse_sub_idx()` to `subst_parse_sub_expr()` (with `idx != 0` guard), accelerating `$arr[var±const]` and `${arr[var±const,var±const]}` without falling back to `paramsubst()` / `getarg()` / `mathevalarg()`.
  - Added `psh_parse_arith_atom()`, `psh_eval_simple_int_arith()`, and `psh_append_zlong()` for inline pure-integer `$((a))`, `$((a+b))`, `$((a-b))`, `$((a*b))` evaluation and base-10 formatting without `matheval()` or `convbase_underscore()`.
  - Added `noinline psh_try_fast_dquote_interp()` invoked from `stringsubst()` for double-quoted words containing multiple `$var` / `$arr[expr]` / `$((expr))` interpolations (building the result in a single 512 B stack pass with one exact `zhalloc`, eliminating quadratic per-substitution allocations and `strlen`/`strcpy` churn).
  - Updated `arithsubst()` to use `psh_eval_simple_int_arith()` + `zhalloc()` + `memcpy()` instead of `hcalloc()` + byte loops + `strcat()`.
- `Src/loop.c`:
  - Fixed a short-string aliasing bug in Round 135's `execcase()` fast path where `ecrawstr()`'s shared 4-byte static buffer for packed 1–3 byte wordcode strings could alias `word_ro` and `lit` (discovered by `C01arith.ztst` `case foo in bar)`). Both `word_ro` and `lit` now decode inline packed strings into separate local stack buffers `wshort[4]` and `pshort[4]`.

## Verification
- `Perf/check-convfloat-loaders.py`: **7/7 matched**.
- `Packaging/check-ohmyzsh.py`: **24/24 Oh My Zsh interactive sessions matched**; source files unchanged.
- Upstream Zsh tests (`A01grammar`, `C01arith`, `D04parameter`): **3/3 passed**.
- Differential + Valgrind Memcheck (10 lines covering multi-`$((...))` + `$batch[i+k]` template, big-int overflow fallback, empty/UTF-8/glob-meta inside `"..."`, standalone `$((...))`, radix reset, 1–3 byte `case` words/patterns): **exact match vs pristine Zsh 5.9.2, 0 Valgrind errors**.

## Benchmarks (`r135` vs `r136`, CPU 13, 9 samples, forward + reverse, identical state hashes)
| Workload | `r135` (ms) | `r136` (ms) | Speedup (fwd) | Speedup (rev) | Cumulative vs `r125` |
|---|---:|---:|---:|---:|---:|
| `z3dfx.drawing/drawing-binning` | 3.997 | **2.111** | **1.89×** | **1.92×** | **3.42×** |
| `zcoder.zsh/coder-skill-fold` | 5.395 | **5.254** | **1.03×** | **1.03×** | **1.53×** |
| `z3dfx.mario/mario-race` | 8.937 | **8.785** | **1.02×** | **1.01×** | **1.41×** |
| `z3dfx*/shooter-step` | 5.166 | **5.098** | **1.01×** | **1.01–1.03×** | **1.45×** |
| `zcoder/zchat-wide-layout` | 22.753 | **22.585** | **1.01×** | **1.01–1.02×** | **1.49×** |
| `zcoder/zchat-layout` | 3.786 | **3.754** | **1.01×** | **1.01×** | **1.08×** |
| `endgame/endgame-world` | 11.132 | **11.036** | **1.01×** | **1.01×** | **1.07×** |
| `zjson` | 24.943 | **24.618** | **1.01×** | — | **2.01×** |
| `zcoder.zsh/coder-paste` | 15.963 | 15.977 | 1.00× | 1.01× | **3.62×** |
| `zchat.zsh/chat-paste` | 39.019 | 39.118 | 1.00× | 1.00× | **2.64×** |

## Binary Size (`size`, unstripped `-O2 -g`)
- `r135`: `.text = 955,062 B`, `.data = 25,752 B`, `.bss = 88,960 B`
- `r136`: `.text = 958,590 B` (`+3,528 B`), `.data = 25,752 B`, `.bss = 88,960 B` (`+0 B`)
