# Round 125: Lazy Static `.bss` Caches (−101.8 KiB `.bss`), Cold-Path Splitting & Balanced PGO Training

## Motivation

Rounds 101–122 grew static `.bss` from **79,040 B** (pristine Zsh 5.9.2) to **190,464 B** (+111.4 KiB), because five bounded caches lived unconditionally in `.bss` of every `psh` process—even short-lived shells and subshells that never run arithmetic or compiled patterns:

- `Src/math.c`: `mbc_small` (59,392 B), `mbc_large` (10,112 B), `mbc_site_cache` (8,192 B), `psh_float_cache` (2,560 B) = **80,256 B**
- `Src/pattern.c`: `pat_cache` = **21,504 B**

Additionally, `mbc_compile()` and `mbc_init_table()` sat inline with hot math VM code, and `Perf/compiler-training.zsh` only exercised a subset of hot paths (missing scalar tail slicing, array reverse-index searches, `(j::)` slices, and float formatting).

## Changes

- **`Src/math.c`**:
  - Converted `mbc_small`, `mbc_large`, `mbc_site_cache`, and `psh_float_cache` from static arrays to lazily allocated bounded `calloc()` pointers via a `PSH_COLD_NOINLINE` helper `psh_lazy_calloc()` (preserving `errno` and queueing signals, with graceful fallback on OOM).
  - Guarded `matheval_site()` with a single `!mbc_site_cache` pointer test.
  - Marked `mbc_compile()` and `mbc_init_table()` with `PSH_COLD_NOINLINE` (`__attribute__((cold, noinline))`) to improve hot VM L1 I-cache density.
- **`Src/pattern.c`**:
  - Converted `pat_cache` to a lazily allocated bounded `calloc()` pointer via cold helper `pat_cache_ensure()` (preserving `errno`, already inside `queue_signals()`, graceful fallback on OOM).
- **`Perf/compiler-training.zsh`**:
  - Extended offline PGO training coverage with checked scalar append/tail-slice, char indexing, array reverse-index search `${arr[(i)[x-z]]}`, `(j::)` joined slices, and float formatting.

## Footprint & Benchmarks (`r122` → `r125`, Phase A Complete)

### Binary Footprint (`size`)

| Build | `.text` | `.data` | `.bss` | Total (`dec`) |
| --- | ---: | ---: | ---: | ---: |
| Pristine Zsh 5.9.2 | `865,160 B` | `25,632 B` | `79,040 B` | `969,832 B` |
| `r122` (`v1.0.0-rc7`) | `907,183 B` | `25,768 B` | `190,464 B` | `1,123,415 B` |
| **`r125` (Phase A)** | `910,118 B` | `25,752 B` | **`88,704 B`** | **`1,024,574 B`** |
| Delta (`r122 → r125`) | `+2,935 B` | `−16 B` | **`−101,760 B (−53.4%)`** | **`−98,841 B`** |

### Customer Benchmarks (`r122` → `r125`, 7 samples, CPU 13, identical state hashes)

All 15 tracked customer workloads are flat or slightly faster (`0.99×–1.02×`) with zero regressions from lazy cache indirection:
- `zfetch/fetch-encode`: `6.829 → 6.702 ms` (**1.02×**)
- `zcoder.zsh/coder-paste`: `58.053 → 57.537 ms` (**1.01×**)
- `zchat.zsh/chat-paste`: `102.213 → 101.469 ms` (**1.01×**)
- `zcoder.zsh/coder-wide-layout`: `33.742 → 33.467 ms` (**1.01×**)
- `zchat.zsh/chat-wide-layout`: `33.802 → 33.458 ms` (**1.01×**)
- `endgame/endgame-world`: `11.860 → 11.724 ms` (**1.01×**)
- `zjson`: `49.351 → 48.936 ms` (**1.01×**)
- `z3dfx.mario/mario-race`, `z3dfx*/shooter-step`, `z3dfx.drawing/drawing-binning`, `coder-layout`, `chat-layout`, `coder-skill-fold`: `0.99×–1.01×` (identical state hashes).

## Verification

- **Updated `Perf/compiler-training.zsh` + Valgrind Memcheck**: passed, 0 errors.
- **Native-loader gate (`Perf/check-convfloat-loaders.py`)**: **7/7 matched**.
- **Unchanged Oh My Zsh gate (`Packaging/check-ohmyzsh.py`)**: **24/24 interactive sessions matched; source files unchanged**.
- **Upstream Zsh suite (`make check`)**: **63 successful test scripts, 0 failures, 3 skipped**.
