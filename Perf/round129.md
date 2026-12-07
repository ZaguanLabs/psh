# Round 129: Zero-Malloc `doshfunc()` Frames & Copy-on-Write `opts[]`

## Goal
Phase B4 of `Perf/roadmap-post-rc7.md`: eliminate per-call heap allocations
and 200-byte option array copies in `doshfunc()` and `execode()`.

## Changes
- `Src/exec.c`, `Src/options.c`, `Src/builtin.c`:
  - Replaced `char opts[OPT_SIZE]` inside `struct funcsave` with a
    copy-on-write snapshot chain (`psh_opts_cow_head`) and moved
    `struct funcsave` onto the C stack (eliminating `zhalloc(320)` and both
    entry/exit 200-byte `memcpy`s whenever a function does not mutate shell
    options—even when `LOCALOPTIONS` is active inside `emulate -L zsh`).
  - Added `psh_opts_cow_materialize()` before persistent `opts[]` mutations in
    `dosetopt()`, `installemulation()`, `bin_emulate()`, `entersubsh()`, and
    `doshfunc()` sticky/tagged paths.
  - Added a 16-slot pool of genuine heap-allocated 9-slot `pparams` vectors
    (`psh_pparams_pool`, guarded against in-place `zrealloc` via
    `psh_pparams_mut_gen` in `bin_shift()`), preserving native `malloc_usable_size()`
    and `freearray()` compatibility while eliminating vector `malloc`/`free`
    on 0..8-argument calls.
  - Added borrowed `funcheap`-owned `argzero` (`psh_borrowed_argzero`, guarded
    in `Src/params.c:argzerosetfn()`), eliminating `ztrdup(argzero)` +
    `zsfree(argzero)` on `FUNCTIONARGZERO` calls, and deduplicated
    `scriptname` / `funcsave->fstack.name`.
  - Replaced `arrlen(zsh_eval_context)` linear scan in `execode()` with O(1)
    `zsh_eval_context_depth`.
  - Guarded `starttrapscope()` / `endtrapscope()` inline in `doshfunc()` when
    no `SIGEXIT` or saved traps are active (exposing `savetraps` in
    `Src/signals.c`).
- `Src/pattern.c`:
  - Added 16-byte `memcmp(..., zpc_disables_zero, ZPC_COUNT)` fast return in
    `savepatterndisables()` and `restorepatterndisables()`.

## Binary Footprint (`size`)
- `r128`: `.text = 924,473 B`, `.data = 25,752 B`, `.bss = 88,736 B`
- `r129`: `.text = 926,813 B` (+2,340 B), `.data = 25,752 B`, `.bss = 88,928 B` (+192 B)

## Customer & Application Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All 19 workloads produced **identical final state hashes**.

| Workload | `r128` (ms) | `r129` (ms) | `r129` vs `r128` | Cumulative vs `r125` |
|---|---:|---:|---:|---:|
| `z3dfx/shooter-step` | 6.101 | **5.544** | **1.10×** (rev 1.11×) | **1.33×** |
| `z3dfx.agy/shooter-step` | 6.328 | **5.509** | **1.15×** (rev 1.10×) | **1.34×** |
| `z3dfx.grok/shooter-step` | 12.521 | **11.787** | **1.06×** (rev 1.11×) | **1.35×** |
| `zjson-encode-array` | 111.180 | **99.697** | **1.12×** (rev 1.03×) | **1.52×** |
| `zjson-encode-object` | 121.007 | **114.525** | **1.06×** (rev 1.05×) | **1.51×** |
| `z3dfx.mario/mario-race` | 12.063 | **11.559** | **1.04×** (rev 1.02×) | **1.09×** |
| `zchat.zsh/chat-paste` | 50.881 | **50.001** | **1.02×** (rev 1.02×) | **2.06×** |
| `zcoder.zsh/coder-paste` | 25.894 | **25.785** | **1.00×** (rev 1.01×) | **2.25×** |
| `zjson` | 28.259 | **28.219** | **1.00×** (rev 1.01×) | **1.78×** |

## Verification
- **`Perf/function-argv-check.zsh`:** passed natively and under Valgrind Memcheck (0 errors).
- **Differential check (nested `localoptions`, `emulate -L`, `0=...` mutation, `FUNCTIONARGZERO`):** exact match against pristine Zsh 5.9.2.
- **Valgrind Memcheck (`Perf/compiler-training.zsh`):** 0 errors.
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Upstream Zsh tests (`C03traps`, `C04funcdef`, `E01options`, `E02xtrace`):** 4/4 passed, 0 failures.
