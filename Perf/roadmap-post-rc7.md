# psh Post-rc7 Master Performance, Memory & Size Plan

**Date:** 2026-12-07
**Baseline:** `v1.0.0-rc7` (`fd744a5`, Rounds 1–122) vs pristine Zsh 5.9.2 (`upstream/zsh-5.9.2`)
**Objective:** Push `psh` from a fast behavior-preserving Zsh fork (**1.84×–8.42×** over Zsh 5.9.2) into the **fastest, leanest, most capable Unix shell in the world**—faster, smaller, and lower-memory than `rc7`, with zero lost functionality, **100% unchanged Oh My Zsh compatibility**, and **≥80% Zsh script compatibility** with every deliberate departure explicitly bounded and documented.

---

## 1. Where We Stand Today (`v1.0.0-rc7` Audit)

Across **122 rounds** (`+8,726 / −742` lines across 59 files in `Src/`), `psh` has already achieved:

- **1.84×–8.42×** wall-clock speedups over pristine Zsh 5.9.2 across all 15 tracked real-world customer workloads (with zero new deliberate language divergences beyond `psh:` diagnostic prefixes and the documented `PM_ARRAY_EXPOSED` / `psh_scope_module_ack` native contracts).
- **63/63** upstream Zsh test scripts passing, **24/24** unchanged Oh My Zsh interactive terminal sessions passing, **14/14** native-loader compatibility checks passing, and full bundled companion suites (`zdraw`, `zjson`, `zmdown`, `zcurl`, `zhtml2md`, `zoup`, `ztoml`).
- **47%–86%** reduction in total `malloc` churn and flat-to-lower `[heap]` RSS (`−16` to `−68 KiB` on sustained heavy workloads).

### The Ceiling We Just Hit

Up through Round 122, almost every gain came from **local fast paths layered on top of Zsh's 1990s interpreter architecture**. That approach leaves two major problems:

1. **Footprint creep:**
   - Binary `.text` grew from **865,160 B** (pristine Zsh 5.9.2) → **907,135 B** (`rc7`, **+42.0 KiB**).
   - Static `.bss` grew from **79,040 B** (pristine) → **190,464 B** (`rc7`, **+111.4 KiB**), driven by eagerly allocated static caches (`mbc_small` 59.4 KiB, `pat_cache` 21.5 KiB, `mbc_large` 10.1 KiB, `mbc_site_cache` 8.2 KiB, `psh_float_cache` 2.6 KiB) that sit in every shell process even when never used.
   - Core `psh` still links **two completely unused shared libraries** (`libpcre2-8.so.0` and `libncursesw.so.6`—zero undefined symbols in core `psh`!) and exports **1,091 dynamic symbols** (`.dynsym` + `.dynstr` + `.gnu.hash` ≈ 54 KiB, `.eh_frame` + `.eh_frame_hdr` ≈ 70 KiB).
2. **Untouched structural ceilings in fresh post-Round-122 profiles:**
   Fresh Callgrind profiles of `.work/r122/psh` (plus post-r121b `zjson`) expose where the remaining **60%–80%** of CPU cycles and syscalls actually go:

| Workload | Total `Ir` (`r122`) | Dominant Untouched Structural Bottlenecks |
| --- | ---: | --- |
| **`zjson`** (r121b) | 1,960.0M | `stringsubst` (9.30%) + `execcmd_exec` (7.64%) + `prefork` (4.91%) + `zhalloc` (4.00%) + `execlist` (3.88%) + `execpline` (2.99%) + `gethashnode2`/`gethashnode` (5.06%) + `remnulargs` (2.31%) + `bin_typeset`/`execbuiltin` (2.61%) + **`pthread_sigmask` (1.06%)** + **`fflush` (1.05%)** + `freejob` (0.87%) |
| **`zcoder/coder-paste`** | 824.0M | `stringsubst` (11.95%) + `execcmd_exec` (7.95%) + `execlist` (5.58%) + `prefork` (4.61%) + `zhalloc` (3.74%) + `execpline`/`execpline2` (4.45%) + `assignsparam` (2.96%, still O(N²) `<4 KiB` & `strlen` on every `+=`!) + `remnulargs` (2.75%) + **`pthread_sigmask`+`signal_block` (2.09% Ir + kernel syscall overhead!)** + `freejob` (1.00%) + **`fflush` (0.98%)** + `bin_typeset` (1.08%) + `evalcond` (0.91%) |
| **`endgame/endgame-world`** | 174.9M | `mbc_exec_vm` (14.01%) + `mbc_eval_with_site` (11.42%) + `execlist` (7.28%) + `stringsubst` (6.84%) + **`dquote_fast_tokenize` (4.75%)** + `execsimple` (3.33%) + `matheval_site` (2.41%) + `getarg` (2.29%) + `gethashnode2` (2.16%) |
| **`z3dfx.drawing/binning`** | 181.5M | `mbc_eval_with_site` (8.21%) + `mbc_exec_vm` (7.17%) + **legacy `zzlex` (5.07%) + `op` (5.00%) + `mathparse` (5.36%) + `getarg`/`getindex` (5.48%)** because `mbc_next()` bails out on `[` array subscripts! + `stringsubst` (5.55%) + `arithsubst` (1.69%) |
| **`z3dfx.mario/mario-race`** | 135.9M | `mbc_eval_with_site` (6.03%) + **legacy `zzlex` (5.72%) + `mathparse` (3.63%) + `op` (3.23%)** because `mbc_next()` bails out on `[` subscripts & `(` math functions! + **`convfloat` → `setlocale` (`getenv` 3.68% + `new_composite_name` 2.01%) + `libc printf` (`hack_digit` 1.49% + `__printf_fp_buffer_1` 1.43%) = ~8.6%!** |
| **Cold startup (`psh -dfc ':'`)** | 1.75M | **`ld.so` relocations/lookups (33.5%)** (bloated by unused `libpcre2`/`libncursesw` + 1,091 exported symbols) + **`createparamtable` / `environ` import (35.7%)** + `init_bltinmods` (11.9%) |
| **Command subst `$(...)` / `$(< file)`** | Code audit | `Src/exec.c:readoutput()` reads in **64-byte chunks** (`inbuf[64]`) and doubles via **`hcalloc(bsiz *= 2)`** (zero-filling & leaking prior blocks on the heap) — 16,384 `read()` syscalls per 1 MiB! |

---

## 2. Clear Goals & Non-Goals

### Goals (Concrete, Measurable Targets)

| Dimension | Metric | `rc7` Baseline | Target End Result |
| --- | --- | --- | --- |
| **Compute / Scripting Speed** | 15 customer workloads vs pristine Zsh 5.9.2 | 1.84×–8.42× | **4×–20× vs pristine Zsh** (**1.8×–4× faster than `rc7`** on every major category: parser, TUI/paste, math/sim, binning, text) |
| **Pure-Shell Loop Throughput** | Hot arithmetic / array / string loops (Phase E) | Interpreter-bound | **5×–15× faster than `rc7`** (approaching Lua-interpreter speed inside Zsh syntax) |
| **Cold Process Startup** | `psh -dfc ':'` instructions & wall time | 1.75M `Ir`, 5 `.so` deps | **≤ 1.0M `Ir` (~40–50% faster cold startup)**, drop 2 dead `.so` deps |
| **Command Substitution & File Read** | `$(< 1 MiB file)` & `$(print ...)` | 64B `read()` + `hcalloc` + `fork()` | **10×–50× faster `$(< file)`**, **10×–30× faster** pure-builtin `$(...)` |
| **O(N²) Container Scaling** | 10k-element `arr+=(x)` & 64 KiB `s+=$ch` | Quadratic (`O(N²)`) | **Linear (`O(N)`)** with O(1) amortized append and O(1) `${#var}` |
| **Memory Footprint (RSS / PSS / BSS)** | Static `.bss` + sustained 20-cycle `[heap]` RSS | 190.5 KiB `.bss` | **≤ 105 KiB static `.bss`** (lazy caches), **≥ 15–30% lower peak/retained RSS** on large workloads, zero unbounded growth |
| **Binary Size (`.text` & ELF)** | Stripped `psh` `.text` & total loadable size | 907.1 KiB `.text`, 923 KiB file | **≤ 860 KiB `.text`** (smaller than pristine Zsh 5.9.2 despite all optimizations!), smaller `.dynsym`/`.eh_frame` |
| **Compatibility** | Oh My Zsh & Zsh ecosystem | 100% OMZ, ~99.9% Zsh | **100% unchanged Oh My Zsh** (all 24+ terminal gates, ZLE, completion, syntax highlighting, history, prompts, async) + **≥80% Zsh compatibility** (targeting >95% in practice, with every deliberate departure documented in `COMPATIBILITY.md`) |
| **Functionality & Safety** | Features, modules, Valgrind/UBSan | Full Zsh + 7 bundled modules | **Zero lost features**, zero Valgrind/Memcheck errors, zero unsafe ownership |

### Non-Goals (Explicit Guardrails)

1. **No Oh My Zsh regressions or workarounds:** We will never patch Oh My Zsh, user themes/plugins, or user dotfiles to make an optimization pass.
2. **No feature removal:** We will not delete ZLE, completion, glob qualifiers, associative arrays, coprocesses, `zsh/*` modules, or bundled companion modules to shrink binary size.
3. **No memory-safety tradeoffs:** Memory corruption, use-after-free, stale native pointers, or silent wrong results are always bugs—never "compatibility tradeoffs."
4. **No unbounded caches:** Every cache/pool must have a hard capacity bound, deterministic invalidation, and verified flat 20-cycle RSS/PSS.
5. **No multithreaded Zsh interpreter:** Core Zsh globals (`paramtab`, `opts`, `jobtab`, `fdtable`, signal state, `cwd`) remain single-threaded; concurrent process supervision belongs in `Pshd/`.
6. **No synthetic-only vanity wins:** Every adopted round must win (or stay neutral while cutting memory/size/complexity) on real customer workloads (`Perf/customer-benchmark.py`, `Perf/applications.py`, OMZ startup/prompt, or `$(...)`/container scaling), not just isolated microbenchmarks.
7. **No touching system Zsh or login shell:** All packaging and activation continues exclusively through `Packaging/build.py`, `Packaging/verify.py verify`, and `Packaging/install.py`.
8. **No speculative full rewrite:** Optimize incrementally, one verifiable round at a time, with differential testing and rollback checkpoints (`v1.0.0-rc0`–`rc7` remain immutable).

---

## 3. Compatibility Budget Policy (≥80% Zsh / 100% Oh My Zsh)

We preserve **existing Zsh behavior by default** across Phases A–D wherever the cost of exact parity is low. Where a **substantial structural speedup (≥15–30% on real workloads or an algorithmic complexity class jump)** is blocked only by an obscure legacy corner case, the ≥80% compatibility budget allows a **deliberate, documented, fallback-safe departure** if and only if:

1. **Oh My Zsh 100% gate passes unchanged** (`Packaging/verify.py ohmyzsh`).
2. **Exact before/after reproducer** and affected scope are recorded in `COMPATIBILITY.md`.
3. **Native module safety is preserved** (explicit SDK bump + rebuild of bundled modules if any `mod_export` struct changes, plus `Packaging/verify.py native-loaders` passing).
4. **A clear fallback or opt-out exists** where practical (e.g., falling back to legacy paths for exotic options like `KSHARRAYS`, `SHWORDSPLIT`, `GLOBSUBST`, `NO_EXEC`, `XTRACE`, or custom `paramtab` hooks).

Likely candidates where deliberate bounded departures may unlock major wins (each decided individually with measurements):
- **Pure-C `convfloat()`** skipping `libc` custom `printf` extensions / `gconv` printf hooks for standard numeric formatting (0 impact on Zsh scripts or OMZ; +8–9% on float-heavy workloads).
- **Non-output builtins skipping `fflush(stdout)`** (only observable if a prior C extension left unflushed `stdout` bytes and expects `local`/`return` to flush them).
- **Fast `doshfunc` / `execsimple` skipping `jobtab` creation** for non-piped, non-background pure builtins and leaf functions (observable only if a trap inspects `$jobstates` for a synchronous builtin that never forks).
- **Optional `struct param` / `struct hashnode` SDK v2 layout** (only if side-table lookups bottleneck Phases D–E; requires rebuilding native modules against matching psh SDK—never breaks Zsh scripts or OMZ).

---

## 4. Phased Actionable Roadmap

Each phase is structured as independent, verifiable rounds (`Round 123+`). Every round follows the mandatory loop: **Profile → Characterize → Implement → Differential + Memcheck + Upstream + OMZ Verify → Paired CPU-Pinned Benchmark + RSS/`size` Check → Keep or Shelve**.

---

### Phase A: Leaner Binary, Faster Startup & Zero-Waste I/O (Rounds 123–126)

*Goal: Immediately recover binary size & `.bss` bloat, cut cold startup by ~40–50%, and eliminate egregious I/O and `O(N)` bugs—building a smaller, faster base before deeper engine work.*

#### A1. Linker Hygiene, Dead Shared-Lib Removal & Symbol Visibility (`configure.ac`, `Packaging/compiler.py`, `Src/Makefile.in`)
- **Finding:** `readelf -d` shows core `psh` links `libpcre2-8.so.0` and `libncursesw.so.6` with **0 undefined symbols** used by core `psh`, and exports **1,091 global dynamic symbols** via `-Wl,-E`. `ld.so` burns **33.5%** of cold startup (`588k / 1,755k Ir`).
- **Action:**
  1. Pass `-Wl,--as-needed` when linking core `psh` so `libpcre2-8` and `libncursesw` remain linked only on `pcre.so` and `curses.so`.
  2. Replace blanket `-Wl,-E` with an auto-generated `--dynamic-list` / version script exporting **only `mod_export` symbols** (already cataloged by Zsh's `.export` build mechanism!). This shrinks `.dynsym`/`.dynstr`/`.gnu.hash` AND allows GCC LTO to internalize, dead-strip, and inline hundreds of internal functions!
  3. Enable `-ffunction-sections -fdata-sections -Wl,--gc-sections` and evaluate `-fno-semantic-interposition` on non-exported units.
  4. Audit `.eh_frame` (70 KiB): verify whether `-fno-asynchronous-unwind-tables` keeps split-debug `gdb` unwinding intact while reclaiming ~60 KiB of binary size.
- **Expected Impact:** −15–25% cold startup, −30–80 KiB binary size, −870 KiB mapped VM per process, better LTO inlining.

#### A2. Fast Cold Startup: Bulk `environ` Import & Lazy Init (`Src/params.c`, `Src/init.c`)
- **Finding:** `createparamtable()` accounts for **35.7% of cold startup** (`626k Ir`), importing each environment variable through full `metafy()` + `assignsparam()` + `mkenvstr()` + hash resizing. `init_bltinmods()` adds another **11.9%**.
- **Action:**
  1. Pre-size `realparamtab` to the next power of 2 covering `special_params + env_count` so startup never rehashes.
  2. In `createparamtable()`, fast-path pure-ASCII `NAME=VALUE` environment entries (check valid identifier + no meta bytes in one pass → allocate `Param` directly and insert with computed hash, borrowing/copying without double `metafy` + `assignsparam` round-trip).
  3. Audit `init_bltinmods()` and `setupvals()` for eager allocations/hash insertions that can be pre-sized or deferred until first access.
- **Expected Impact:** −25–35% additional cold startup (combined A1+A2: **~40–50% faster `psh -dfc ':'`**).

#### A3. Bulk `readoutput()` & Instant `evalcond()` `strlen()` Fix (`Src/exec.c`, `Src/cond.c`)
- **Finding:**
  - `Src/exec.c:4846–4886` (`readoutput`) reads `$(...)` and `$(< file)` in **64-byte `read()` syscalls** (`inbuf[64]`) and grows via **`hcalloc(bsiz *= 2)`** (zero-filling & abandoning prior heap blocks).
  - `Src/cond.c:350,374` (`case 'n'` and `case 'z'`) calls `strlen(left)` just to test `*left != '\0'` / `*left == '\0'`!
- **Action:**
  1. Fix `case 'n': return !*left;` and `case 'z': return !!*left;` in `Src/cond.c`.
  2. Rewrite `readoutput()`:
     - Use an 8 KiB stack buffer (`inbuf[8192]`) instead of 64 bytes.
     - For `$(< file)` (`simple_redir_name`), call `fstat()` and pre-allocate exact size (+ headroom for metafication) for a single `read()` loop.
     - Replace `hcalloc(bsiz *= 2)` with `zhalloc` + `hrealloc` (no zero-fill, in-place trailing heap growth!).
     - Add SWAR 8-byte bulk check (`has_meta_byte`): if a chunk contains no `NUL` and no byte in `0x83..0xa2`, `memcpy()` the entire chunk directly instead of byte-by-byte `imeta()`.
- **Expected Impact:** **10×–50× faster `$(< file)` and large `$(cmd)`**, **−50% peak heap RSS** during command substitution.

#### A4. Lazy Static `.bss` Caches, Cold-Path Splitting & Richer PGO Training (`Src/math.c`, `Src/pattern.c`, `Packaging/train-compiler.py`, `Packaging/compiler.py`)
- **Finding:** `.bss` jumped from 79 KiB → 190.5 KiB (`mbc_small` 59.4 KiB + `pat_cache` 21.5 KiB + `mbc_large` 10.1 KiB + `mbc_site_cache` 8.2 KiB = **99.2 KiB** sitting in every non-math/short-lived process!). Meanwhile `Packaging/train-compiler.py` only trains PGO on `compiler-training.zsh` + `zjson`, leaving float math, loops, paste, pattern matching, and OMZ interactive code untrained!
- **Action:**
  1. Lazy-allocate `mbc_small`, `mbc_large`, `mbc_site_cache`, `psh_float_cache`, and `pat_cache` on first use via a single `calloc` (freeable or bounded, zero overhead after first init check via pointer test) → immediately reclaims **~99 KiB of static `.bss`** in non-math/short-lived shells!
  2. Annotate cold error/diagnostic/trace helpers (`zerr`, `zwarn`, `XTRACE` printers, VM fallback paths) with `__attribute__((cold, noinline))` and enable `-freorder-blocks-and-partition` under PGO to tighten L1 I-cache density.
  3. Expand `Packaging/train-compiler.py` with checked, offline, self-contained training kernels covering float math, array/scalar loops, string paste/layout, pattern matching, `[[ ... ]]` conditionals, `local`/function calls, and completion/prompt expansion.
- **Expected Impact:** Static `.bss` **190.5 KiB → ~92 KiB**, better I-cache hit rate, **+3–8% wall-time boost** across non-JSON workloads from balanced PGO training.

---

### Phase B: Direct Wordcode Execution & Zero-Syscall Command Dispatch (Rounds 127–131)

*Goal: Attack the single largest remaining interpreter tax (~35–45% of `zjson` and `coder-paste`!): Zsh's per-statement `execpline` → `child_block` → `initjob` → `execcmd_exec` → `doshfunc` → `fflush` pipeline.*

#### B1. Conditional `fflush(stdout)` & Zero-Syscall `execsimple` for Pure Builtins and Shell Functions (`Src/exec.c`, `Src/parse.c`, `Src/builtin.c`)
- **Finding:**
  - `Src/exec.c:4285` calls `fflush(stdout)` unconditionally after **every** builtin (`local`, `return`, `break`, `continue`, `shift`, `true`, `false`, `setopt`, `unset`), burning **20.5M Ir (1.05%)** on `zjson` and **8.1M Ir (0.98%)** on `coder-paste`.
  - Every `WC_SIMPLE` and `WC_TYPESET` command—even with zero pipes, zero redirections, and zero backgrounding—goes through `execpline()` → **`child_block()` (`rt_sigprocmask` syscall)** → `initjob()` → `execpline2()` → `execcmd_analyse()` → `execcmd_exec()` (17.7 KiB) → `freejob()` → **`child_unblock()` (`rt_sigprocmask` syscall)**!
- **Action:**
  1. Mark non-output builtins with an internal flag (`BINF_NO_STDOUT` or check `stdout` buffer dirty state) to skip `fflush(stdout)` when no output occurred.
  2. Add a direct fast path in `execlist()` / `execpline()` for synchronous, non-piped, non-redirected, non-prefixed `WC_SIMPLE` and `WC_TYPESET` commands when `!how_async && !list_pipe && !sigtrapped[SIGDEBUG] && !isset(XTRACE) && !isset(AUTORESUME)`:
     - Resolve command directly without `child_block()` / `initjob()` / `freejob()` / `child_unblock()` or `save[10]`/`mfds[10]` setup!
     - Dispatch directly to `Shfunc`, `bin_return`, `bin_break`, `bin_true`, `bin_shift`, or fast `WC_TYPESET` handler; fall back immediately to `execpline()` on any external command, redirection, `VAR=val cmd`, precommand modifier, or error.
- **Expected Impact:** **−10% to −20% wall time** on call-heavy workloads (`coder-paste`, `chat-paste`, `zjson`, `coder-skill-fold`, OMZ startup/prompts) by eliminating **millions of `rt_sigprocmask` syscalls** and `execpline`/`execcmd_exec` overhead.

#### B2. Wordcode Inline Cache (IC) for Command Resolution (`Src/exec.c`, `Src/hashtable.c`, `Src/parse.c`)
- **Finding:** Inside loops, every call to a shell function or builtin re-scans `has_token(cmdarg)` and hashes `cmdarg` into `shfunctab` and `builtintab` (`gethashnode` + `findtoken` = ~3% Ir).
- **Action:**
  1. Maintain a tiny global epoch `psh_cmdtab_gen` incremented whenever `shfunctab` or `builtintab` mutates (add/remove/disable/enable/autoload).
  2. Add a bounded direct-mapped IC table keyed by permanent wordcode `pc` caching `(pc, psh_eprog_gen, psh_cmdtab_gen, HashNode hn, is_shfunc)`.
  3. On hit for a literal command word (`!htok`), jump straight to `Shfunc` or `Builtin` without `ecgetstr`, `has_token`, or hash lookup!
- **Expected Impact:** **−3–6%** on function/builtin-dense loops (`coder-paste`, `zjson`, `endgame`, `mario`).

#### B3. Fast `WC_TYPESET` Path (`local`, `integer`, `float`, `typeset`) (`Src/exec.c`, `Src/builtin.c`, `Src/params.c`)
- **Finding:** `local ch="${1:-}" key="${2:-}"` builds a `LinkList` of `args`, a `LinkList` of `struct asgment` nodes via `zhalloc`, parses flags in `execbuiltin()`, and enters the 17 KiB `bin_typeset` + `typeset_single` machinery (`~3.5–4.5% Ir` in `zjson` and `coder-paste`).
- **Action:**
  - Directly from `WC_TYPESET` wordcode, handle the common shapes (`local a b=val`, `local -i i=0`, `local -F f=0.0`, `local -a arr=()`, `local -A map=()`):
    - Expand single scalar values directly (reusing `try_simple_paramsubst` without `LinkList`),
    - Create/shadow the local `Param` directly from the `struct param` pool + mark `scope_levels[locallevel]` in one step,
    - Fall back to `bin_typeset` on any exotic flag (`-r`, `-x`, `-U`, `-T`, `-L`, `-R`, `-Z`, `-u`, `-l`, `-p`, `-m`, special/tied/readonly target, or array/key-value literal).
- **Expected Impact:** **−3–6%** on `zjson`, `coder-paste`, `chat-paste`, `coder-layout`, OMZ functions.

#### B4. Zero-Malloc Shell Function Frames (`doshfunc`) (`Src/exec.c`, `Src/params.c`)
- **Finding:** Every shell function call (`10,000+` calls in `coder-paste`/`chat-paste`) executes:
  - `zshcalloc(argc * 8)` + `N × ztrdup` (`malloc`!) + `N × free` for `pparams` and `argzero`
  - `memcpy(funcsave->opts, opts, ~200)` on entry (even when `LOCALOPTIONS` is unset and no option changes!)
  - `arrlen(zsh_eval_context)` linear scan in `execode()`
  - `NEWHEAPS`/`OLDHEAPS` full heap list swap + `starttrapscope`/`endtrapscope` + `startpatternscope`/`endpatternscope`
- **Action:**
  1. **Zero-malloc `pparams`:** Maintain a small fixed stack/pool of `char *` argument frames (up to e.g. 16 args, 64 nesting levels) holding borrowed heap strings (allocated on caller's heap or a small per-frame bump buffer). Copy-on-write (`pparams` promoted to `zalloc`) only if `shift`, `set --`, `argv[i]=...`, or `unset argv` mutates it! Also borrow `argzero` when `!FUNCTIONARGZERO` or unchanged.
  2. **Copy-on-write `opts[]` snapshot:** Track `opts_saved_epoch`; only copy the ~200-byte `opts[]` array when `LOCALOPTIONS` / sticky emulation is active OR lazily inside `dosetopt()`/`bin_emulate()` on the first option write at that `locallevel`.
  3. **O(1) `zsh_eval_context_depth`:** Track `alen` in a `static int` instead of calling `arrlen(zsh_eval_context)` on every `execode()`.
  4. **Fast `doshfunc` / `runshfunc` leaf path:** Stack-allocate `struct funcsave` (compact layout excluding lazy `opts[]`), skip `starttrapscope`/`endtrapscope` when `!nsigtrapped && !isset(LOCALTRAPS)`, skip `startpatternscope` when `!isset(LOCALPATTERNS)`, and use `pushheap`/`popheap` instead of `NEWHEAPS`/`OLDHEAPS` when safe (verified against heap-escape tests).
- **Expected Impact:** **−8–15%** on `coder-paste`, `chat-paste`, `zjson`, `coder-skill-fold`, and heavy recursive Zsh code; **−30–50%** reduction in `malloc`/`free` churn during function calls.

#### B5. Zero-Copy `evalcond()` & Direct `WC_ASSIGN` Expansion (`Src/cond.c`, `Src/exec.c`, `Src/subst.c`)
- **Finding:**
  - `[[ $ch == 'x' ]]`, `[[ -n $buf ]]`, `[[ $a == $b ]]`, `[[ -v map[k] ]]` allocate heap copies via `ecgetstr(EC_DUPTOK)`, construct a `LinkList` in `singsub()`, run `prefork`/`stringsubst`/`remnulargs`/`untokenize`, and invoke `pattrycond`.
  - Plain scalar assignments `x=$y`, `x="$y"`, `x+=$ch` build a `LinkList`, copy onto heap, `untokenize()`, then `ztrdup()` (second copy + `malloc`) before calling `assignsparam()`!
- **Action:**
  1. **Direct `evalcond()` fast path:** Peek raw wordcode strings for `[[ -n $var ]]`, `[[ -z $var ]]`, `[[ -v var ]]`, `[[ $var == lit ]]`, `[[ $var != lit ]]`, `[[ $var == $var2 ]]`, `[[ $a -eq/-ne/-lt/-gt/-le/-ge $b ]]`. Read `Param` directly (zero `zhalloc`, zero `LinkList`, zero `pattrycond` for non-glob literals!).
  2. **Direct `WC_ASSIGN` scalar fast path in `addvars()`:** When `WC_ASSIGN_SCALAR` has a simple RHS (literal, `$var`, `"$var"`, `${var[idx]}`, `$((expr))`), evaluate directly into `assignsparam()`—for `+=`, pass `(ptr, len)` directly to the scalar append path with **ZERO temporary `ztrdup` + `zsfree` allocation!**
- **Expected Impact:** **−5–10%** on `coder-paste`, `chat-paste`, `fetch-encode`, `zjson`, `endgame`.

---

### Phase C: Unified Next-Gen Math & Float Engine (Rounds 132–135)

*Goal: Eliminate the 25–30% legacy math fallback in `drawing-binning` and `mario-race`, cut `convfloat` overhead by 8×, remove hash lookups from hot math VMs, AND shrink `Src/math.c` `.text` by ~6–10 KiB!*

#### C1. Pure-C Zero-Locale IEEE-754 Float Formatting (`convfloat`) (`Src/params.c`)
- **Finding:** `mario-race` spends **~8.6% of total `Ir`** in `convfloat()`: `setlocale(LC_NUMERIC, "POSIX")` (`getenv` 3.68% + `new_composite_name` 2.01%) + `sprintf` (`hack_digit` 1.49% + `__printf_fp_buffer_1` 1.43%). Round 40 proved thread-locale `uselocale()` cannot safely wrap `libc printf` due to `gconv`/printf plugins.
- **Action:**
  - Implement a compact, self-contained pure-C IEEE-754 decimal formatter (Dragonbox / Ryu-printf or exact fast fixed-point + Ryu shortest/precision formatting, ~3–4 KiB `.text`) directly inside `convfloat()` when `fout == NULL` (or writing to `fout` via `fwrite()`):
    - Handles `%.*f` (`PM_FFLOAT`), `%.*e` (`PM_EFLOAT`), and `%.*g` (default 17 sig digits) with exact IEEE-754 round-to-even parity against glibc `POSIX` locale.
    - **Zero `setlocale()` calls, zero `libc printf()` calls** → completely immune to Round 40's `gconv`/`printf`-hook interaction!
    - Retain legacy `setlocale`+`sprintf` fallback only if a future edge case (e.g., extreme `digits > 64`) arises.
    - Document in `COMPATIBILITY.md` that `convfloat` formats IEEE-754 floats directly rather than routing through `libc` custom `printf` extensions.
- **Expected Impact:** **−8–10%** on `mario-race`, `shooter-step`, and all floating-point-heavy Zsh code!

#### C2. Extend Math Bytecode VM to Array Subscripts & Builtin Math Functions (`Src/math.c`, `Src/module.c`)
- **Finding:** `Src/math.c:988` rejects every math expression containing `[` or `(`. Consequently:
  - `drawing-binning` falls back to legacy `zzlex`/`mathparse`/`op`/`getarg`/`getindex` for **~25% of total `Ir`** (`((x0=psh_batch[psh_i], ...))`)!
  - `mario-race` & `shooter-step` fall back for **~20% of total `Ir`** (`sin(...)`, `cos(...)`, `sqrt(...)`, `track_s[i]`, `ai_s[i]`, `level_tile[idx]`)!
- **Action:**
  1. Add compact VM opcodes:
     - `MBC_LOAD_ARR_ELEM (arr_vid)` (pops 1-based/0-based index, reads integer/float element via `array_lengths` confirmed prefix + fast decimal/float parse, zero `getarg`/`getindex`/`fetchvalue`!).
     - `MBC_STORE_ARR_ELEM (arr_vid)` & `MBC_C_ARR_OP` (in-place integer/float element write on owned `PM_ARRAY` using cached prefix!).
     - `MBC_CALL_MATH1 (fn_id)` / `MBC_CALL_MATH2 (fn_id)` for direct C `double`/`zlong` math functions (`sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sqrt`, `abs`, `int`, `floor`, `ceil`, `rint`, `log`, `log10`, `exp`, `pow`, `hypot`, `fmod`, `min`, `max`), validated against the `zsh/mathfunc` registry epoch so user-redefined math functions still override cleanly!
  2. Raise large-tier expression limits (e.g., lazy-allocated compact variable-length bytecode buffer instead of fixed `80B`/`384B` structs!) so complex expressions in `mario-race` / `drawing-binning` never overflow `MBC_SMALL_OPS=48` or `MBC_LARGE_VARS=16`.
- **Expected Impact:** **1.25×–1.6×** speedup on `drawing-binning`, `mario-race`, `shooter-step`, and `z3dfx*`!

#### C3. Direct `Param *` Slot Caching in Math VM + Fast `$(( ... ))` (`arithsubst`) (`Src/math.c`, `Src/subst.c`)
- **Finding:** Even when `endgame-world` hits `mbc_exec_vm` 100%, `mbc_eval_with_site` (11.42%) + `mbc_exec_vm` (14.01%) + `gethashnode2` (2.16%) + `__strcmp_avx2` (2.32%) spend **~15%+ of total `Ir`** re-looking up the exact same `Param *` pointers in `realparamtab` on every single loop iteration! And `$(( x0 - ox ))` in `drawing-binning` still goes through `arithsubst()` → `matheval()` (bypassing site caching!).
- **Action:**
  1. Maintain a global `psh_param_struct_gen` counter incremented on `addhashnode`/`removenode`/rehash/`createparam`/`unsetparam`/`endparamscope` (parameter topology changes—NOT value writes!).
  2. Cache resolved `Param *pms[nvars]` directly inside each `mbc_site_entry` alongside `(param_struct_gen, locallevel)`. On match (the 99.9% inner-loop case!), **zero hash lookups and zero `strcmp` calls**—every variable read/write is a single `pms[arg]->u.val` / `pms[arg]->u.dval` memory access!
  3. Wire `$(( ... ))` in `Src/subst.c:arithsubst()` directly into `mbc_eval()` + inline integer-to-ASCII formatting (skipping `convbase`/`dupstring` overhead).
- **Expected Impact:** **1.20×–1.40×** on `endgame-world`, **1.15×–1.30×** on `drawing-binning`, `mario-race`, `shooter-step`!

#### C4. Unify `mbc_exec_vm` & `mbc_exec_vm_mixed` with Threaded Dispatch (`Src/math.c`)
- **Finding:** `mbc_exec_vm` (**9,844 B**) and `mbc_exec_vm_mixed` (**6,838 B**) duplicate **16.7 KiB of `.text`** and suffer indirect switch-branch mispredicts.
- **Action:**
  - Unify the two VMs using compact opcode layout + GCC computed-goto threaded dispatch (`static const void *dispatch[] = { &&op_... };` under `#ifdef __GNUC__`, portable `switch` fallback elsewhere), keeping a tight int-only fast core and shared mixed-float handlers.
  - Replace the fixed 69.5 KiB static `mbc_small`/`mbc_large` arrays with a compact lazy-allocated bytecode arena (e.g., 16–24 KiB arena storing exact-sized compiled programs instead of padding every tiny `++i` expression to 464 bytes!).
- **Expected Impact:** **−6–10 KiB `.text`**, **−40–55 KiB `.bss`/memory**, and **+5–12% faster** VM dispatch!

---

### Phase D: O(1) Containers, Parse-Time Wordcode Metadata & Subshell/Spawn Speed (Rounds 136–140)

*Goal: Kill every remaining `O(N²)` container/string pattern, eliminate the ~20% repeated wordcode rescanning tax, and accelerate `$(...)` / external spawning / Oh My Zsh.*

#### D1. Geometric-Growth Owned Scalars & Arrays (True O(1) Amortized `+=` & O(1) Indexing) (`Src/params.c`)
- **Finding:**
  - `s+=$ch` in `assignsparam()` still calls `strlen(z)` on every append and `zalloc`+`memcpy`+`zsfree` for every append `< 4096` bytes (`O(N²)`!).
  - `arr+=($x)` still allocates a brand-new `char **` of exact size `len + n + 1` and copies all `len` pointers on every append (`O(N²)`!).
- **Action:**
  1. Extend the ABI-safe owned-container metadata side-table (indexed by `pm` / `pm->u.str` / `pm->u.arr`, gated by `PM_ARRAY_EXPOSED` and a symmetric `PM_SCALAR_EXPOSED` private flag bit for native mutable loans) to track:
     - **Scalars:** `(byte_len, alloc_cap, char_len, is_pure_ascii)` →
       - `s+=$ch` appends directly at `pm->u.str + byte_len` with **zero `strlen()`** and geometric doubling (`cap = max(32, cap * 2)`), turning 10,000-char paste and `fetch-encode` accumulation from O(N²) to O(N)!
       - Pure-ASCII `is_pure_ascii` bit makes `${#s}` O(1) and `${s[i]}` / `${s[a,b]}` **O(1) direct pointer arithmetic** (zero cursor scan)!
     - **Arrays:** `(exact_len, alloc_cap)` →
       - `arr+=($x)` writes `arr[len++] = val; arr[len] = NULL;` in place with geometric doubling (`cap = max(16, cap * 2)`), maintaining a valid NULL terminator at `arr[len]` at all times for 100% reader/native-module compatibility!
       - `${#arr}` and `arr[-1]` become guaranteed O(1)!
  2. Cap max over-allocation slack (e.g., shrink or skip slack above a configurable bound, and release unused capacity on `unset`/reassignment) so retained RSS stays lean!
- **Expected Impact:** **1.15×–1.5×** on `coder-paste`, `chat-paste`, `fetch-encode`, `zjson`, `drawing-binning`; **10×–100×** on large-array / large-string accumulation scripts!

#### D2. Parse-Time Wordcode Metadata Bitflags (`Src/parse.c`, `Src/subst.c`, `Src/exec.c`, `Src/glob.c`)
- **Finding:** In `zjson` and `coder-paste`, `stringsubst` (9.3–12.0%) + `prefork` (4.6–4.9%) + `remnulargs` (2.3–2.8%) + `findtoken` (0.9–1.0%) + `ecgetstr` (1.1%) + `dquote_fast_tokenize` (4.75% of `endgame`!) spend **~20% of total CPU** re-scanning immutable wordcode strings on every single loop iteration to rediscover that `"foo"` has no `$`, no `<(...)`, no braces, no `~`, no globs, and no `Nularg`!
- **Action:**
  1. Compute a compact 1-byte per-word metadata flag table attached to permanent `Eprog`s (stored in an optional sidecar array on `struct eprog`—zero `.zwc` format breakage for existing compiled files; v2 `.zwc` can serialize it too):
     - `WCF_PLAIN_LITERAL` (no tokens, no quotes, no `$`, no `~`/`=`, no braces, no wildcards → **skip `ecgetstr` copy, `stringsubst`, `remnulargs`, `hasbraces`, `filesub`, `globlist`, `untokenize` completely!**)
     - `WCF_SIMPLE_DQUOTE_PARAM` (exact `Dnull Qstring var Dnull` → direct O(1) lookup, skip `stringsubst` scanner!)
     - `WCF_NO_PROCSUB` / `WCF_NO_GLOB` / `WCF_NO_BRACES` / `WCF_NO_NULLARGS`
  2. Pre-tokenize static subscript/double-quoted wordcode strings once on first execution (caching the tokenized form on permanent `Eprog`!) to wipe out `dquote_fast_tokenize` (`4.75%` of `endgame`!).
- **Expected Impact:** **1.15×–1.30×** across **ALL** workloads (`zjson`, `coder-paste`, `chat-paste`, `endgame`, `fetch-encode`, `coder-wide-layout`, OMZ)!

#### D3. Fast Associative Arrays (`PM_HASHED`) & Hash Table Acceleration (`Src/hashtable.c`, `Src/params.c`, `Src/subst.c`)
- **Finding:** `gethashnode2` + `gethashnode` + `__strcmp_avx2` still account for **5–7% of `zjson` and `mario-race`**, and associative array accesses `${map[key]}` / `map[key]=val` / `${+map[key]}` miss `try_simple_paramsubst()` and `assignsparam()` fast paths completely.
- **Action:**
  1. Extend `try_simple_paramsubst()` and `assignsparam()` to fast-path `${map[key]}`, `${+map[key]}`, and `map[key]=val` for standard `PM_HASHED` tables with plain ASCII/literal or `$var` keys (zero `fetchvalue`/`getindex`/`parse_subscript`).
  2. Pre-hash / inline fast length+first-4-byte comparison in `gethashnode2()` and optimize `addhashnode2()` load-factor & power-of-2 bucket growth.
  3. Optimize `getkeystring()` (`1.18%` of `coder-paste`!) and `haswilds()` (`1.12%` of `chat-paste`!) with fast ASCII/SWAR scans.
- **Expected Impact:** **−4–8%** on `zjson`, `endgame`, `coder-paste`, and associative-array-heavy apps (`Podex`, `pcoder.psh`, OMZ `zsh-syntax-highlighting`).

#### D4. No-Fork Pure-Builtin `$(...)`, `posix_spawn` External Launch & OMZ Interactive Polish (`Src/exec.c`, `Src/hist.c`, `Src/prompt.c`, `Src/glob.c`)
- **Finding:**
  - `$(print ...)`, `$(printf ...)`, `$(pwd)`, `$(echo ...)` currently pay a full `pipe()` + `fork()` + `entersubsh()` + `waitpid()` (~150–400 µs per call!).
  - Simple external commands (`git status`, `rg`, `ls`) still use `fork()` instead of `posix_spawn()` (copying page tables of large interactive/TUI shells with multi-MiB heaps!).
  - Interactive OMZ startup loads history files and scans `fpath`/globs on every new terminal.
- **Action:**
  1. **In-process no-fork `$(...)` for pure builtins:** Detect single-command `$(print ...)`, `$(printf ...)`, `$(echo ...)`, `$(pwd)` with no redirections/side-effect options (`-v`, `-s`, `-z`, `-u`, `-p`), capture output into an in-memory buffer (`open_memstream` or direct buffer hook), and return directly with **zero `fork()`**! (Carefully preserve subshell isolation for parameter expansions with `:=` / side effects by bailing to `fork()` whenever any side-effecting expansion token is present.)
  2. **Fast `posix_spawn()` external command path:** For simple synchronous external commands with standard redirections and no traps/special pre-exec hooks, use `posix_spawn()` instead of `fork()+execve()` (massive win on Linux when the parent shell has a large RSS—like OMZ or TUI apps!).
  3. **Profile & optimize real OMZ startup + prompt rendering:** Measure `Packaging/check-ohmyzsh.py` sessions with Callgrind; optimize `hist.c` bulk history reading, `prompt.c:putpromptchar()`, and `glob.c` directory entry buffering while keeping **100% unchanged OMZ**.
- **Expected Impact:** **10×–30× faster** pure-builtin `$(...)`, **2×–5× faster** external spawning from large shells, noticeably snappier interactive OMZ startup & prompt latency!

---

### Phase E: Frontier Tier — Hot-Loop & Leaf-Function Super-Bytecode VM (Rounds 141+)

*Goal: Break out of statement-by-statement shell interpretation completely—reaching **Lua-interpreter / fastest-shell-in-the-world** performance on pure-shell compute, parsing, layout, and TUI rendering.*

#### E1. Unified Control-Flow + Expression Bytecode VM (`Src/vm.c` or unified with `Src/math.c`)
- **Architecture:**
  - When a `for ((...))`, `while`, `repeat`, or leaf shell function in permanent wordcode crosses a small hotness threshold (e.g., executed ≥ 4 times), run a fast linear single-pass compiler over its wordcode body.
  - Compile the hot subset directly into flat register/stack bytecode:
    - Integer & float arithmetic (`(( ... ))`, `$(( ... ))`, math functions)
    - Local & global scalar/int/float/array/hash reads, writes, `+=`, `${#var}`, `${s[i]}`, `${s[a,b]}`, `${arr[i]}`, `${arr[(i)pat]}`
    - Conditionals (`[[ -n/-z/-v/==/!=/-eq/-lt/... ]]`, `if`/`elif`/`else`, `&&`, `||`)
    - Loops (`for ((...))`, `while`, `repeat`, `break`, `continue`), `local`, `return`
    - Direct `Param *` slot caching (guarded by `psh_param_struct_gen` & `locallevel`)
  - **Seamless Deoptimization:** Any unsupported statement (external command, pipe, `eval`, trap, dynamic `setopt`, special-parameter getter/setter, signal pending) falls back cleanly to Zsh's normal `execlist()` at exact statement boundaries with zero semantic drift!
  - **Compactness:** Shares the unified bytecode engine from Phase C4 (replacing the separate ad-hoc math VM rather than stacking another VM on top!) so `.text` stays compact and L1 I-cache stays hot.
- **Expected Impact:** **3×–10× additional speedup** on hot pure-shell loops (`zjson`, `endgame-world`, `mario-race`, `drawing-binning`, `coder-wide-layout`, `coder-paste`, `fetch-encode`), pushing total speedup to **10×–40× vs pristine Zsh 5.9.2**!

#### E2. JIT Research Gate (Strict Kill Criteria — Only After E1)
- Do **not** build a native machine-code JIT unless Phase E1 profiling proves bytecode dispatch itself (after threaded dispatch + direct `Param *` slots) accounts for **≥ 35% of runtime** across ≥ 5 real customer workloads AND a minimal x86-64/ARM64 template emitter stays under **+32 KiB `.text`**, passes W^X security constraints, and preserves 100% OMZ + Valgrind hygiene. Otherwise, stop at the ultra-clean, portable, compact C super-bytecode VM!

---

## 5. Verification, Benchmarking & Footprint Gates (Every Round)

No round is accepted into `main` or packaged without passing **all** of the following:

1. **Correctness & Compatibility Gates:**
   - Differential fuzz/torture suite against pristine Zsh 5.9.2 (`C`, `C.UTF-8`, `fr_FR.UTF-8` locales; `MULTIBYTE`/`NO_MULTIBYTE`; `KSHARRAYS`, `NO_UNSET`, `SHWORDSPLIT`, `GLOBSUBST`, `OCTALZEROES`, `ERREXIT`, `XTRACE`, traps).
   - Upstream Zsh suite: `make check` (63/63 passing; any deliberate documented departure explicitly classified, never silently deleted).
   - Valgrind Memcheck on all touched C paths (`0` errors, `0` leaks on repeated cycles).
   - Full `Packaging/verify.py verify`:
     - **24/24** unchanged Oh My Zsh interactive PTY sessions (`Packaging/check-ohmyzsh.py`),
     - **14/14** native-library loader checks (`Packaging/verify.py native-loaders`),
     - All 7 bundled module suites (`zdraw`, `zjson`, `zmdown`, `zcurl`, `zhtml2md`, `zoup`, `ztoml`).
2. **Performance Gates (Isolated & Idle):**
   - Paired alternating CPU-pinned (`--cpu 13`, 9 samples, forward + reverse starting orders) runs of `Perf/customer-benchmark.py` and `Perf/applications.py` verifying **bit-identical final application state hashes**.
   - Cold startup (`psh -dfc ':'`), `$(< file)` / `$(...)`, container scaling (`arr+=(x)` / `s+=$ch`), and OMZ startup wall-time tracking.
3. **Memory & Binary Size Gates:**
   - `size` (`.text`, `.data`, `.bss`) and `readelf -S` / `ldd` recorded on every round.
   - 20-cycle Linux `/proc` `smaps_rollup` (`[heap]` RSS, `RssAnon`, `Pss`) via `Perf/memory-checkpoints.py` + DHAT total `malloc` churn verifying flat/lower memory and zero unbounded growth.

---

## 6. Clear End Result ("Definition of Done")

When Phases A–E complete, `psh` will deliver:

1. **Unmatched Speed:**
   - **4×–20×+ faster than pristine Zsh 5.9.2** (and **2×–6× faster than `v1.0.0-rc7`**) across real-world parsing, TUI layout/paste, math/simulation, geometry binning, and scripting workloads.
   - **~40–50% faster cold startup** (`psh -dfc ':'` ≤ 1.0M `Ir`), **10×–50× faster** `$(< file)` and pure-builtin `$(...)`, **2×–5× faster** external spawning from large shells, and **O(N) linear scaling** on large string/array building.
2. **Smaller & Leaner Than Pristine Zsh:**
   - Stripped `.text` **≤ 860 KiB** (smaller than pristine Zsh 5.9.2's 865 KiB!), static `.bss` **≤ 105 KiB** (down from 190.5 KiB), **zero dead shared library dependencies** (`libpcre2-8` and `libncursesw` removed from core `psh`), and **15–30% lower peak/retained RSS** on sustained heavy workloads.
3. **Rock-Solid Compatibility & Zero Lost Functionality:**
   - **100% unchanged Oh My Zsh** (every interactive PTY gate: themes, plugins, syntax highlighting, completion, history, prompts, async hooks).
   - **≥80% Zsh compatibility** (targeting >95% real-world parity), every deliberate architectural tradeoff explicitly documented with reproducers and fallbacks in `COMPATIBILITY.md`.
   - Complete Zsh feature set + all bundled ZaguanLabs native modules (`zdraw`, `zjson`, `zmdown`, `zcurl`, `zhtml2md`, `zoup`, `ztoml`) + `pshd` supervision intact and verified via `Packaging/verify.py verify`.

---

## 7. Immediate Next Step (Recommended Starting Point)

Start with **Phase A (Rounds 123–126)** in order—it is low-risk, immediately shrinks `.text`/`.bss`/`.so` dependencies, speeds up cold startup and `$(< file)` dramatically, and establishes a cleaner, faster, PGO-balanced baseline before tackling **Phase B (Zero-Syscall Command Dispatch)** and **Phase C (Pure-C `convfloat` + Array/Mathfunc Unified VM)**:

1. **Round 123 (A1 + A3 quick wins):** Drop dead `libpcre2-8`/`libncursesw` (`-Wl,--as-needed`), fix `evalcond()` `strlen()` bug, and rewrite `readoutput()` (`inbuf[8192]` + `fstat()` + `hrealloc` + SWAR bulk copy).
2. **Round 124 (A2):** Bulk `environ` import in `createparamtable()` + pre-sized startup tables.
3. **Round 125 (A4):** Lazy-allocate static `.bss` caches (~99 KiB reclaimed) + cold-path splitting + expanded PGO training corpus.
4. **Round 126 (B1):** Conditional `fflush(stdout)` + zero-syscall `execsimple` bypass for pure builtins & shell functions.
