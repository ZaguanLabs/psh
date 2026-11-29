# Round 118: Math Function Lookup Cache and Zero-Allocation `callmathfunc()`

## Motivation

Post-Round-117 Callgrind profiling of `z3dfx.mario/mario-race` revealed two major bottlenecks inside Zsh's math-function dispatch path:

1. **`Src/module.c:getmathfunc()`** (`9.82M Ir` / `3.70%` of `mario-race`): Performed a linear linked-list walk over all ~40 `zsh/mathfunc` entries calling `strcmp` **311,822 times**.
2. **`Src/math.c:callmathfunc()`**: For every C numeric math-function call (`sin`, `cos`, `abs`, `int`, `sqrt`, `floor`, `ceil`, `atan`, `hypot`), Zsh allocated a `dupstring(o)`, a `LinkList`, per-argument `zhalloc(sizeof(mnumber))` + `LinkNode`s, a final `argv` array, and ran a full recursive `mathevall()` parse even for single-argument expressions like `sin(player_angle)`, `abs(s0)`, `int(player_x)`, and `sqrt(dx*dx+dy*dy)`.

## Retained Experiment (`r118` vs `r118b` vs `r118c`)

- **`r118` (rejected):** Adding `MBC_CALL_MF1`/`MBC_CALL_MF2` directly into `struct math_bc_small` (+4.9 KiB BSS) cut `mario-race` by `−3.0%` (`−9.9M Ir`), but Callgrind ablation showed `−9.1M Ir` (92%) came from `getmathfunc()`'s cache alone while expanding `mbc_small` and adding a generation check regressed `zfetch/fetch-encode` by `+2.5%`.
- **`r118b` (control):** Keeping only the 32-entry `getmathfunc()` cache (`+288 B` BSS) preserved the `mario-race` (`−3.2%/−2.7%`) and `drawing-binning` (`−1.8%/−1.0%`) gains with zero `fetch-encode` regression.
- **`r118c` (accepted):** Pairing the 32-entry `getmathfunc()` cache with a zero-allocation `callmathfunc()` stack buffer + `sargv[4]` + single-argument `mbc_eval()` fast path delivered **nearly double the `mario-race` win (`−5.1%/−5.3%`) AND `−2.1%` to `−3.2%` across all three `shooter-step` workloads**, with zero `mbc_small` bloat and zero regressions.

## Changes

- **`Src/module.c` & `Src/builtin.c`**:
  - Added a bounded 32-entry direct-mapped cache `mathfunc_cache[32]` (256 B BSS) in `getmathfunc()`, invalidated in `removemathfunc()`, `addmathfunc()`, `deletemathfunc()`, `bin_functions()` (`functions -M`), and guarded on head-pointer changes (`mathfunc_cache_head != mathfuncs`). Autoload stubs (`p->module && !(p->flags & MFF_USERFUNC)`) bypass the cache until loaded.
  - Added first-byte check before `strcmp` in both cache hits and linked-list fallback.
- **`Src/math.c:callmathfunc()`**:
  - Uses a 128-byte stack buffer (`sbuf`) instead of `dupstring(o)` for short call strings.
  - For C numeric math functions (`!(f->flags & (MFF_STR|MFF_USERFUNC))`), evaluates arguments into a 4-element stack array `mnumber sargv[4]` (spilling cleanly to `LinkList` if `argc > 4`), and tries `mbc_eval(a, 1, &sargv[0], &used)` when `a[used] == '\0'` before falling back to recursive `mathevall()`.

## Memory & Binary Impact

- `.text`: `874,616 → 875,597 B` (`+981 B`).
- `.bss`: `187,840 → 188,128 B` (`+288 B`).
- Heap allocations: eliminates 5–6 `zhalloc()` calls per C math-function invocation.

## Benchmarks (`r117` `89e72ad` → `r118c`, `-O2 -g`, CPU 13, 9 alternating samples)

| Workload | Forward (`r117 → r118c`) | Reverse (`r117 → r118c`) | State |
|---|---:|---:|---|
| `z3dfx.mario/mario-race` | `13.803 → 13.095 ms` (**−5.1% / 1.05×**) | `13.882 → 13.150 ms` (**−5.3% / 1.06×**) | identical |
| `z3dfx/shooter-step` | `7.699 → 7.471 ms` (**−3.0% / 1.03×**) | `7.772 → 7.548 ms` (**−2.9% / 1.03×**) | identical |
| `z3dfx.agy/shooter-step` | `7.791 → 7.540 ms` (**−3.2% / 1.03×**) | `7.775 → 7.615 ms` (**−2.1% / 1.02×**) | identical |
| `z3dfx.grok/shooter-step` | `7.769 → 7.556 ms` (**−2.7% / 1.03×**) | `7.758 → 7.596 ms` (**−2.1% / 1.02×**) | identical |
| `endgame/endgame-world` | `12.950 → 12.696 ms` (**−2.0%**) | `12.881 → 12.723 ms` (**−1.2%**) | identical |
| `zfetch/fetch-encode` | `9.507 → 9.398 ms` (**−1.1%**) | `9.480 → 9.328 ms` (**−1.6%**) | identical |
| `z3dfx.drawing/drawing-binning` | `7.353 → 7.300 ms` (**−0.7%**) | `7.433 → 7.328 ms` (**−1.4%**) | identical |
| `zchat.zsh/chat-wide-layout` | `41.551 → 41.268 ms` (**−0.7%**) | `41.432 → 41.094 ms` (**−0.8%**) | identical |
| `zcoder.zsh/coder-paste` | `69.552 → 69.157 ms` (**−0.6%**) | `69.273 → 68.747 ms` (**−0.8%**) | identical |
| `zchat.zsh/chat-paste` | `115.385 → 114.990 ms` (**−0.3%**) | `117.090 → 116.062 ms` (**−0.9%**) | identical |

## Verification

- `Perf/math-compare.py`: 15,300/15,300 arithmetic cases matched across 5 locales.
- Valgrind Memcheck on 1-arg/2-arg `zsh/mathfunc` calls, `functions -M`/`+M`, and `zmodload -u`/`zmodload`: 0 errors.
- Upstream Zsh test suite (`make check`): **63/63 scripts passed, 0 failures, 3 skipped**.
