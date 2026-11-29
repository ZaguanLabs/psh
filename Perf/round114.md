# Round 114: Float-Capable Math Bytecode VM & Epoch-Keyed Site Cache

## Motivation

Fresh Callgrind profiling of `v1.0.0-rc4` (`pgo-lto`) showed two large remaining costs inside `Src/math.c`:

1. **`mario-race` / `shooter-step` missed the math bytecode VM entirely** because physics and rendering state variables are `typeset -F` (`PM_FFLOAT` with `stdfloat_gsu`) and expressions contain float literals (`.`, e.g. `0.5`, `32.0*dt`). Every evaluation fell back to the full recursive-descent parser `mathparse()` + `zzlex()`.
2. **Site-cache ping-pong eviction**: `mbc_hdr` stored only a single `Wordcode site`/`site_gen`, so when multiple wordcode sites shared the same compiled math expression (or collided across the 128-entry `mbc_site_cache`), they evicted each other's fast-path binding and forced repeated FNV-1a scans and bytecode cache lookups.

## Changes (`Src/math.c`)

1. **Epoch-keyed 256-entry `mbc_site_cache`**:
   - Replaced `bc->site`/`bc->site_gen` with a monotonic `unsigned long bc->epoch` on `struct mbc_hdr` and `se->bc_epoch` on `struct mbc_site_entry`, doubled `MBC_SITE_CACHE_SIZE` from 128 to 256, and verified `vw.h->valid == 1 && vw.h->epoch == se->bc_epoch` on dispatch. Multiple wordcode sites can now bind simultaneously to the same compiled bytecode entry without evicting one another.
2. **Mixed integer/float math bytecode VM (`mbc_exec_vm_mixed`)**:
   - Allowed `.` in `mbc_bad_char` and added `MBC_PUSH_FCONST`, `MBC_F_MIXED`, `MBC_F_FROUND_NEAREST`, and `MBC_F_HAS_BITOP`.
   - Replaced `zlong consts[]` with `union mbc_const { zlong l; double d; } consts[]` (zero extra slot bytes) plus `unsigned const_fmask` in `mbc_hdr`; float constants deduplicate via raw-bit `memcmp` so `+0.0` and `-0.0` stay distinct.
   - Added `mbc_lex_float()`: exact `<= 15`-digit integer-valued floats compile without rounding-mode dependence; non-integer floats compile via `math_lex_plain_float()` only under `FE_TONEAREST`, `LC_GLOBAL_LOCALE`, and zero FP-exception/`errno` changes (`MBC_F_FROUND_NEAREST`).
   - Added `mbc_exec_vm_mixed()` supporting `PM_INTEGER` (`stdinteger_gsu`), `PM_FFLOAT`/`PM_EFLOAT` (`stdfloat_gsu`), and numeric `PM_SCALAR`, preserving Zsh's exact `op()`, `bop()` (`(zlong)d` coercion for `&&`/`||`), `?:` (`d != 0.0`), `!` (`!d`), `setmathvar()` (`same_pm==0` vs `same_pm==1` return types), `uselocale()`, and `fegetround()` semantics.
   - Pure-integer expressions keep running on the tight `zlong`-only `mbc_exec_vm()` and auto-upgrade cleanly to `MBC_F_MIXED` on pre-write bailouts (`if (demote && !wrote)`).
   - Multi-write `mbc_exec_vm_mixed` pre-verifies all variables and bails before op 0 if any bitop or `PM_INTEGER` write could narrow/bail mid-expression, guaranteeing zero partial mutations on fallback.

## Memory Impact

- Static `.bss`: `161,504 → 166,624 B` (`+5,120 B` for 256-entry site cache and header fields).
- Heap allocations: `0`.

## Benchmarks (`r113` `c5ea57e` → `r114`, `-O2 -g`, CPU 13, 9 alternating samples)

| Workload | Forward (`r113 → r114`) | Reverse (`r113 → r114`) | State |
|---|---:|---:|---|
| `z3dfx.mario/mario-race` | `14.573 → 13.442 ms` (**−7.8% / 1.08×**) | `14.537 → 13.494 ms` (**−7.2% / 1.08×**) | identical |
| `zfetch/fetch-encode` | `9.466 → 9.202 ms` (**−2.8% / 1.03×**) | `9.646 → 9.309 ms` (**−3.5% / 1.04×**) | identical |
| `endgame/endgame-world` | `12.799 → 12.603 ms` (**−1.5%**) | `12.807 → 12.566 ms` (**−1.9%**) | identical |
| `z3dfx/shooter-step` | `7.741 → 7.620 ms` (**−1.6%**) | `7.802 → 7.664 ms` (**−1.8%**) | identical |
| `z3dfx.agy/shooter-step` | `7.738 → 7.612 ms` (**−1.6%**) | `7.801 → 7.657 ms` (**−1.8%**) | identical |
| `z3dfx.grok/shooter-step` | `7.715 → 7.601 ms` (**−1.5%**) | `7.861 → 7.727 ms` (**−1.7%**) | identical |
| `zcoder.zsh/coder-skill-fold` | `9.167 → 9.038 ms` (**−1.4%**) | `9.247 → 9.123 ms` (**−1.3%**) | identical |
| `zchat.zsh/chat-wide-layout` | `41.469 → 40.941 ms` (**−1.3%**) | `42.254 → 41.703 ms` (**−1.3%**) | identical |
| `zcoder.zsh/coder-wide-layout` | `41.451 → 41.064 ms` (**−0.9%**) | `42.094 → 41.665 ms` (**−1.0%**) | identical |
| `zchat.zsh/chat-paste` | `116.249 → 115.786 ms` (**−0.4%**) | `119.744 → 118.767 ms` (**−0.8%**) | identical |
| `zcoder.zsh/coder-paste` | `69.368 → 69.110 ms` (**−0.4%**) | `71.511 → 70.779 ms` (**−1.0%**) | identical |
| `zjson` | `54.886 → 54.793 ms` (**−0.2%**) | `55.023 → 54.558 ms` (**−0.8%**) | identical |
| `z3dfx.drawing/drawing-binning` | `7.367 → 7.347 ms` (−0.3%) | `7.361 → 7.368 ms` (+0.1%) | identical |

## Verification

- 20/20 targeted float-bytecode edge cases matched `/usr/bin/zsh`.
- `Perf/math-compare.py`: 15,300/15,300 cases matched across 5 locales (`C`, `C.UTF-8`, `fr_FR.UTF-8`, `nb_NO.UTF-8`, `tr_TR.UTF-8`).
- `Perf/math-storage-compare.py`: 144/144 stack-storage cases matched.
- `Perf/check-math-locale-module.py --memcheck`: 267,776/267,776 checks passed across 8 locales (caught and fixed a thread-local `uselocale(fr_FR.UTF-8)` guard for integer-valued float literals like `0.0`).
- `Perf/check-math-counter-module.py --memcheck`: `passed=True`.
- Upstream Zsh test suite (`make check`): **63/63 scripts passed, 0 failures, 3 skipped**.
