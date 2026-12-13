# Rounds 137–146 Performance, Footprint, and Ergonomics Summary (Pre-rc10)

All ten rounds below were developed on `main` post-`v1.0.0-rc9` (`cf66ec5`), preserving
100% unchanged Oh My Zsh compatibility and introducing **zero** new compatibility
departures in `COMPATIBILITY.md`.

## Summary of Rounds

| Round | Focus | Key Changes |
| --- | --- | --- |
| **137** | Pure-C IEEE-754 `convfloat()` | Exact `__uint128_t` scaling/rounding in `Src/params.c`, gated by `dl_iterate_phdr` library load/unload counter + 1-time `snprintf` probe (`psh_cf_hooks_clean()`). Verified 1,555,200/1,555,200 bit-for-bit oracle matches, 10/10 locale/printf matches, and 7/7 native-loader gate passes. |
| **138** | ELF `--dynamic-list`, `.eh_frame`, `pshd` strip/LTO | `configure.ac` / `Src/Makefile.in` replace `-rdynamic` with `-Wl,--dynamic-list=zsh.dynlist` (derived from `zsh.export`), cutting exported `.dynsym` symbols from 1,112 → 534 (−52%). `Packaging/compiler.py` adds `-fno-asynchronous-unwind-tables` (retaining `-g` split DWARF). `Packaging/build.py` and `Pshd/Makefile` compile `libexec/pshd` with `-flto -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -Wl,--gc-sections` and split debug symbols (323 KB → 71 KB, −78%). |
| **139** | PC-keyed word-peek & assign inline caches | Lazy 1024-entry `psh_word_ic` and 512-entry `psh_assign_ic` in `Src/params.c`, wired into `Src/cond.c`, `Src/loop.c`, `Src/exec.c`, plus O(1) `psh_scalar_caps` length reuse in `psh_peek_eval_pm()`. |
| **140** | Geometric whole-array append & fast `PM_HASHED` | Lazy 64-entry `psh_arr_caps` geometric buffer growth in `setarrvalue_len()` + O(1) `array_length_full()`; fast `PM_HASHED` assignment (`psh_try_fast_hash_assign()`) and lookup (`${+var}`, `${+map[k]}`, `$map[k]`, `${map[k]:-def}`) in `Src/subst.c`. |
| **141** | 2-tier pattern cache & fast condition matchers | Lazy 8-entry `pat_large_cache` (up to 128 B exp / 1536 B prog) and `psh_raw_pat_cache` for `${~var}` in `Src/pattern.c`; zero-alloc pure-ASCII `*lit*` / `*lit` / `lit*` fast path in `Src/cond.c`. |
| **142** | Composite hash keys, arithmetic subscripts & `prefork`/`globlist` bypass | Pure side-effect-free arithmetic subscripts in `psh_parse_fast_arr_idx()`; composite associative keys (`terrain[$x,$y]`) in `Src/params.c` and `Src/subst.c`; `PREFORK_PSH_ALL_PLAIN` bypass in `Src/subst.c`/`Src/exec.c`; UTF-8/ASCII fast skips in `hasbraces()` (`Src/glob.c`) and `haswilds()` (`Src/pattern.c`). |
| **143** | `posix_spawn()` for simple commands & `$(cmd)` | `psh_try_posix_spawn_simple()` (non-`MONITOR`) and `psh_try_posix_spawn_getoutput()` (even in interactive shells) in `Src/exec.c`, avoiding full page-table copy on external spawns from high-RSS shells. |
| **144** | Cold startup & `hist.c` I/O buffering | Defer `getpwuid()` at startup in `Src/init.c`/`Src/utils.c` when `$HOME` is set (0 `/etc/passwd` opens on startup); stack `hostbuf[256]` and skip redundant `LOGNAME` lookup in `Src/params.c`; 64 KiB `setvbuf` + 4 KiB initial buffer in `readhistfile()` (`Src/hist.c`). |
| **145** | Phase E Hot-Loop Super-Bytecode VM | Register-unboxed computed-goto integer loop VM (`psh_exec_for_lvm()` / `psh_exec_while_lvm()`) in `Src/math.c` + `Src/loop.c`, compiling `for ((...))` / `while` / `until`, nested loops, `if`/`elif`/`else`, `&&`/`||`, `break [N]`/`continue [N]`, and `:`/`true`/`false` into a single bytecode stream with provably safe divisors and periodic `errflag`/`SIGINT` checks. |
| **146** | `pshd` ergonomics, opt-in `psh/util` + `psh/prof`, PGO training | Added `pshd_exec` one-shot builtin (`Src/Modules/psh_pshd.c`), autoloadable `pshd_zle_attach` / `pshd_zle_detach` (`Pshd/functions/`), zero-core-bloat opt-in modules `psh/util` (`psh_b64enc`, `psh_b64dec`, `psh_urlencode`, `psh_urldecode`, `psh_sha256`, `psh_monons`, `psh_strwidth`) and `psh/prof` (`psh_memstat`), and expanded `Perf/compiler-training.zsh`. |

## Verification Gate Summary (`1.0.0-rc9-a02a6807df02`, PGO-LTO)

- **Upstream Zsh 5.9.2 test suite (`make check`):** **63/63 passed**, 0 failures, 3 skipped.
- **Unchanged Oh My Zsh interactive PTY gate (`Packaging/check-ohmyzsh.py`):** **24/24 passed**; source files unchanged.
- **Native-loader compatibility gate (`Perf/check-convfloat-loaders.py`):** **7/7 matched** (`ordinary-C`, `interpreter-preload-C`, `interpreter-preload-C.UTF-8`, `unused-codec`, `startup-codec`, `late-codec`, `clear-codec-marker`).
- **IEEE-754 `convfloat` differential oracle (`Perf/check-convfloat.py`):** **1,555,200/1,555,200 matched**.
- **`pshd` test suite + protocol fuzzer:** **27/27 passed** + 300,000 ASan/UBSan + 50,000 Valgrind fuzz iterations.
- **Valgrind Memcheck:** **0 errors** across every round's torture tests, `psh/util`, and `psh/prof`.

## Footprint Comparison (Staged PGO-LTO: rc9 `f5b2f1c4cf1e` vs rc10-cand `a02a6807df02`)

| Metric | Pristine Zsh 5.9.2 | rc9 PGO-LTO | rc10-cand PGO-LTO | Delta vs rc9 |
| --- | ---: | ---: | ---: | ---: |
| `bin/psh` file size (stripped + split debug) | — | 946 KB | **866 KB** | **−80 KB (−8.5%)** |
| `bin/psh` ELF `.text` + rodata | — | 932,365 B | **844,858 B** | **−87,507 B (−9.4%)** |
| `bin/psh` `.dynsym` defined exports | — | 1,112 | **534** | **−578 (−52.0%)** |
| `libexec/pshd` file size | — | 323 KB | **71 KB** | **−252 KB (−78.0%)** |
| `libexec/pshd` ELF `.text` | — | 73,145 B | **65,466 B** | **−7,679 B (−10.5%)** |
| Idle `-dfc` RSS (`smaps_rollup`) | 3,612 kB | 3,612 kB | **3,464 kB** | **−148 kB** |
| Idle `-dfc` PSS (`smaps_rollup`) | 1,322 kB | 1,344 kB | **1,243 kB** | **−101 kB** |
| Idle `-dfc` Private_Dirty / Anon | 284 kB | 276 kB | **268 kB** | **−8 kB** |

## Head-to-Head Performance (CPU 13, 9 alternating samples, PGO-LTO)

All 14 customer workloads and `zjson` verified bit-identical state hashes across Pristine Zsh 5.9.2, rc9 PGO-LTO, and rc10-cand PGO-LTO.

| Workload | Pristine Zsh 5.9.2 | rc9 PGO-LTO | rc10-cand PGO-LTO | vs rc9 | vs Pristine |
| --- | ---: | ---: | ---: | ---: | ---: |
| `endgame/endgame-world` | 54.690 ms | 9.562 ms | **5.513 ms** | **1.73×** | **9.92×** |
| `z3dfx.mario/mario-race` | 34.058 ms | 8.153 ms | **5.932 ms** | **1.37×** | **5.74×** |
| `z3dfx.agy/shooter-step` | 16.787 ms | 4.751 ms | **3.679 ms** | **1.29×** | **4.56×** |
| `z3dfx.grok/shooter-step` | 16.722 ms | 4.724 ms | **3.670 ms** | **1.29×** | **4.56×** |
| `z3dfx/shooter-step` | 16.783 ms | 4.723 ms | **3.686 ms** | **1.28×** | **4.55×** |
| `zjson` (`Perf/applications.py`) | — | 20.617 ms | **17.704 ms** | **1.16×** | — |
| `zcoder.zsh/coder-wide-layout` | 123.131 ms | 18.897 ms | **16.779 ms** | **1.13×** | **7.34×** |
| `zchat.zsh/chat-wide-layout` | 122.640 ms | 18.765 ms | **16.779 ms** | **1.12×** | **7.31×** |
| `zcoder.zsh/coder-layout` | 6.824 ms | 3.295 ms | **2.990 ms** | **1.10×** | **2.28×** |
| `zchat.zsh/chat-layout` | 6.779 ms | 3.267 ms | **3.022 ms** | **1.08×** | **2.24×** |
| `zcoder.zsh/coder-skill-fold` | 18.973 ms | 4.482 ms | **4.238 ms** | **1.06×** | **4.48×** |
| `zfetch/fetch-encode` | 48.207 ms | 2.868 ms | **2.749 ms** | **1.04×** | **17.54×** |
| `z3dfx.drawing/drawing-binning` | 18.002 ms | 1.921 ms | **1.892 ms** | **1.02×** | **9.51×** |
| `zcoder.zsh/coder-paste` | 132.743 ms | 12.383 ms | **12.329 ms** | **1.00×** | **10.77×** |
| `zchat.zsh/chat-paste` | 237.659 ms | 29.834 ms | **29.902 ms** | **1.00×** | **7.95×** |
| `200× /bin/true` (big-RSS shell) | 231.81 ms | 76.99 ms | **56.31 ms** | **1.37×** | **4.12×** |
| `200× $(/bin/echo hi)` (big-RSS) | 251.14 ms | 96.61 ms | **75.92 ms** | **1.27×** | **3.31×** |
| `loop-vm nested-2d-if (200×200)` | 29.74 ms | 5.53 ms | **1.56 ms** | **3.54×** | **19.06×** |
| `loop-vm collatz (1..3000)` | 138.87 ms | 27.61 ms | **3.92 ms** | **7.04×** | **35.43×** |
| Cold startup (`-dfc ':'`) | 0.581 ms | 0.548 ms | **0.543 ms** | **1.01×** | **1.07×** |
