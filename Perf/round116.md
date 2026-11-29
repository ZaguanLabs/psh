# Round 116: Bounded 2-Way Set-Associative Compiled-Pattern Cache

## Motivation

Callgrind profiling on `r114`/`r115` showed `patcompile_impl()` + `patcompcharsset()` consuming **101.3M inclusive instructions (`4.03%`)** of `zjson` across 252,055 pattern compilations, plus heavy repeated compilation in `coder-skill-fold`, `chat-paste`, `coder-paste`, `fetch-encode`, and Oh My Zsh syntax highlighting.

Compiled Zsh `Patprog` blobs are flat, position-independent byte buffers using relative offsets only, and compilation of non-file patterns (`!(inflags & (PAT_FILE|PAT_ANY))`, `endexp == NULL`) is a pure function of:

- Pattern bytes after `remnulargs(exp)`
- `inflags & ~(PAT_PURES|PAT_HAS_EXCLUDP|PAT_STATIC|PAT_ZDUP)`
- Four compile-time options (`EXTENDEDGLOB`, `KSHGLOB`, `SHGLOB`, `MULTIBYTE`)
- `zpc_disables[0..ZPC_COUNT-1]`

## Changes (`Src/pattern.c`)

- Added a bounded 2-way set-associative static BSS cache `pat_cache[32][2]` (`64` entries, max pattern length `64` B, max compiled `Patprog` `256` B, 1-bit per-set victim toggle).
- Cache lookup runs only when `!(patflags & (PAT_FILE|PAT_ANY))`, `endexp == NULL`, and `memcmp(zpc_disables, zpc_disables_zero, ZPC_COUNT) == 0` (so `disable -p` and direct native mutations to `mod_export zpc_disables` remain 100% honored without invalidation hooks).
- On a hit:
  - `PAT_STATIC` returns `(Patprog)e->prog.bytes` directly (zero allocations, zero copies).
  - Default heap requests allocate via `zhalloc(e->copy_size)` and `memcpy`, clearing `PAT_STATIC|PAT_ZDUP`.
  - `PAT_ZDUP` requests allocate via `zalloc(e->copy_size)` and `memcpy`, preserving `PAT_STATIC|PAT_ZDUP`.
- **Direct-mapped vs 2-way experiment (retained):**
  - Initial direct-mapped `pat_cache[64]` (`r116`) suffered `96,031` conflict misses out of `252,055` calls on `zjson` (61.9% hit rate; `−29.6M Ir` vs `r115`, `zjson` `−2.0%/−1.4%`, and slight conflict regression on `coder-wide-layout`).
  - Switching to 2-way set-associative `pat_cache[32][2]` (`r116b`, identical 64 slots / `+21.5 KiB` BSS) cut an additional `21.6M Ir` (`−51.2M Ir` total on `zjson`) and eliminated the wide-layout conflict misses.

## Memory Impact

- Static `.bss`: `166,624 → 188,160 B` (`+21,536 B` for 64 bounded slots).
- Heap allocations: `0` (and avoids `patout` `zrealloc` churn).

## Benchmarks (`r115` `1803ae8` → `r116b`, `-O2 -g`, CPU 13, 9 alternating samples)

| Workload | Forward (`r115 → r116b`) | Reverse (`r115 → r116b`) | State |
|---|---:|---:|---|
| `zcoder.zsh/coder-skill-fold` | `9.078 → 8.332 ms` (**−8.2% / 1.09×**) | `9.099 → 8.327 ms` (**−8.5% / 1.09×**) | identical |
| `zjson` | `53.554 → 51.434 ms` (**−4.0% / 1.04×**) | `53.769 → 51.688 ms` (**−3.9% / 1.04×**) | identical |
| `zfetch/fetch-encode` | `9.463 → 9.205 ms` (**−2.7% / 1.03×**) | `9.480 → 9.190 ms` (**−3.1% / 1.03×**) | identical |
| `z3dfx.mario/mario-race` | `13.823 → 13.445 ms` (**−2.7% / 1.03×**) | `13.656 → 13.361 ms` (**−2.2% / 1.02×**) | identical |
| `zcoder.zsh/coder-paste` | `69.812 → 67.845 ms` (**−2.8% / 1.03×**) | `71.343 → 70.087 ms` (**−1.8% / 1.02×**) | identical |
| `zchat.zsh/chat-paste` | `116.022 → 113.255 ms` (**−2.4% / 1.02×**) | `116.092 → 113.462 ms` (**−2.3% / 1.02×**) | identical |
| `z3dfx/shooter-step` | `7.704 → 7.545 ms` (**−2.1%**) | `7.654 → 7.562 ms` (**−1.2%**) | identical |
| `z3dfx.agy/shooter-step` | `7.690 → 7.535 ms` (**−2.0%**) | `7.702 → 7.538 ms` (**−2.1%**) | identical |
| `z3dfx.grok/shooter-step` | `7.672 → 7.535 ms` (**−1.8%**) | `7.623 → 7.549 ms` (**−1.0%**) | identical |
| `zchat.zsh/chat-layout` | `4.550 → 4.473 ms` (**−1.7%**) | `4.544 → 4.460 ms` (**−1.8%**) | identical |
| `zchat.zsh/chat-wide-layout` | `41.502 → 41.106 ms` (**−1.0%**) | `41.917 → 41.579 ms` (**−0.8%**) | identical |
| `endgame/endgame-world` | `12.754 → 12.649 ms` (**−0.8%**) | `12.843 → 12.778 ms` (**−0.5%**) | identical |
| `zcoder.zsh/coder-wide-layout` | `41.542 → 41.365 ms` (**−0.4%**) | `41.455 → 41.257 ms` (**−0.5%**) | identical |

## Verification

- `Perf/pattern-compare.py`: 7,182 `C` + 14,364 `C.UTF-8` checks, 0 differences.
- Valgrind Memcheck on `EXTENDEDGLOB`, `(#b)` backrefs, reverse subscript `[(ib:...)]`, `${s//p/r}`, `disable -p`, and `enable -p`: 0 errors.
- Upstream Zsh test suite (`make check`): **63/63 scripts passed, 0 failures, 3 skipped**.
