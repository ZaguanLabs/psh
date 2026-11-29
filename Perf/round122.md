# Round 122: Per-Level Scope Bucket Tracking and Direct `assignsparam()` Fast Path

## Motivation

Post-Round-121 profiling identified two pervasive shell-runtime overheads affecting almost every customer workload:

1. **Full active-local bitmap scans on every function return (`Src/hashtable.c:psh_scanparamscope`)**: `scope_bits` tracked every bucket containing *any* local parameter at *any* `locallevel > 0`. On every function return (`endparamscope()`), `psh_scanparamscope()` visited all buckets across all outer scopes and invoked `scanendscope()` on every node inside them (`600,427` calls = `50.9M Ir` / `3.15%` of `chat-paste`, `26.1M Ir` / `2.65%` of `coder-paste`, `62.8M Ir` / `3.2%` of `zjson`), even when the exiting inner function declared zero or two local variables.
2. **Redundant identifier scanning and dispatch in `assignsparam()` (`Src/params.c`)**: Every plain scalar/integer assignment (`x=$y`, `ch=$text[i]`, `escaped+=$ch`, `INPUT_PASTE_BUF+="$ch"`, `ZJSON_POS=...`) scanned the variable name four times (`isident()` → `strchr('[')` → `fetchvalue()`/`itype_end()` → `gethashnode2()`), ran `assignstrvalue()` + `mathevali()` for plain decimal integer strings (`33.4M Ir` in `zjson`), and used `strncpy()` + `strcpy()` + `strcat()` for scalar `+=` append (`3.48M Ir` in `__strncpy_avx2` on `fetch-encode`).

## Changes

- **`Src/hashtable.c`**:
  - Added a bounded per-level bucket tracker `scope_levels[64]` (up to 16 sorted `unsigned short` buckets per level, `2,176 B` BSS, zero heap allocations, no public ABI change) plus `scope_max_level` and `scope_high_overflow`.
  - Updated `addhashnode2()` to mark `scope_bits` and `scope_levels` only when `ht == scope_owner` and `((Param)hn)->level > 0` (avoiding global `level == 0` writes polluting `scope_bits`).
  - Updated `scope_rebuild()` to walk `pm->old` chains so shadowed outer locals remain indexed after table expansion or native-module rebuilds.
  - Updated `psh_scanparamscope()` with two fast paths:
    - $O(1)$ immediate return when `!scope_high_overflow && scope_max_level <= locallevel` (zero locals at the exiting level).
    - Sorted per-level bucket loop when `!scope_high_overflow && scope_max_level == locallevel + 1 && count != 0xffff`, preserving exact ascending bucket scan order and falling back seamlessly to `scope_bits` if any callback invalidates tracking or adds work above `locallevel`.
- **`Src/Modules/param_private.c`** and **`Src/params.c`**:
  - Updated `param_private.c` (`pm->level -= 1`) to call `psh_scope_setlevel(pm, pm->level - 1)` and `scanendscope()` to call `psh_scope_mark(pm)` when restoring a shadowed special parameter with `pm->level > 0`.
  - Added a direct fast path at the top of `assignsparam()` for plain ASCII identifier assignments to existing ordinary `PM_SCALAR` (set and `+=` append, including `zrealloc` growth for `>= 4096`-byte prefixes) and `PM_INTEGER` (plain non-octal base-10 literals up to 18 digits, preserving `lastbase = -1`), bypassing `isident()`, `strchr()`, `getvalue()`, `fetchvalue()`, `assignstrvalue()`, and `mathevali()`.
  - Replaced `strncpy()` + `strcpy()` + `strcat()` in `assignstrvalue()` with direct `memcpy()` calls.

## Benchmarks (`r121b` → `r122`, 9 samples, CPU 13, identical state hashes)

| Workload | Forward (`r121b → r122`) | Reverse (`r122 → r121b`) | Speedup |
|---|---:|---:|---:|
| `zchat.zsh/chat-wide-layout` | `39.563 → 35.097 ms` (`-11.3%`) | `35.164 → 39.825 ms` (`-11.7%`) | **1.13×** |
| `zcoder.zsh/coder-wide-layout` | `40.039 → 35.893 ms` (`-10.4%`) | `35.139 → 40.007 ms` (`-12.2%`) | **1.12–1.14×** |
| `zfetch/fetch-encode` | `7.620 → 6.959 ms` (`-8.7%`) | `7.931 → 8.585 ms` (`-7.6%`) | **1.09×** |
| `zcoder.zsh/coder-skill-fold` | `8.709 → 8.209 ms` (`-5.7%`) | `8.413 → 9.139 ms` (`-7.9%`) | **1.06–1.08×** |
| `zjson` | `46.966 → 44.463 ms` (`-5.3%`) | `67.526 → 71.010 ms` (`-4.9%`) | **1.06×** |
| `zcoder.zsh/coder-paste` | `63.374 → 60.216 ms` (`-5.0%`) | `59.690 → 62.538 ms` (`-4.6%`) | **1.05×** |
| `zchat.zsh/chat-paste` | `111.406 → 106.651 ms` (`-4.3%`) | `105.941 → 110.503 ms` (`-4.1%`) | **1.04×** |
| `zchat.zsh/chat-layout` | `4.207 → 4.048 ms` (`-3.8%`) | `4.072 → 4.234 ms` (`-3.8%`) | **1.04×** |
| `zcoder.zsh/coder-layout` | `4.205 → 4.069 ms` (`-3.2%`) | `4.091 → 4.225 ms` (`-3.2%`) | **1.03×** |
| `z3dfx/shooter-step` | `7.487 → 7.447 ms` (`-0.5%`) | `8.070 → 7.903 ms` (`+2.1%`) | **1.00×** |
| `z3dfx.agy/shooter-step` | `7.545 → 7.478 ms` (`-0.9%`) | `8.474 → 10.027 ms` (`-15.5%`) | **1.01×** |
| `z3dfx.grok/shooter-step` | `7.604 → 7.585 ms` (`-0.2%`) | `7.980 → 8.191 ms` (`-2.6%`) | **1.01×** |
| `endgame/endgame-world` | `12.167 → 12.245 ms` (`+0.6%`) | `12.839 → 12.743 ms` (`+0.8%`) | **0.99×** |
| `z3dfx.mario/mario-race` | `12.568 → 12.602 ms` (`+0.3%`) | `13.423 → 13.355 ms` (`+0.5%`) | **1.00×** |
| `z3dfx.drawing/drawing-binning` | `7.235 → 7.314 ms` (`+1.1%`) | `7.598 → 7.497 ms` (`+1.3%`) | **0.99×** |

## Footprint & Verification

- Binary size (`size`): `.text` `902,999 → 907,183` (+4.2 KiB), `.data` `25,768 → 25,768` (**+0 B**), `.bss` `188,256 → 190,464` (+2.2 KiB).
- Differential torture test (72-deep recursion, >16 locals/scope, zero-local inner functions, shadowing + `unset`, hashtable expansion mid-scope, `IFS`/`LC_ALL` special restoration, `zsh/param/private`, `ALLEXPORT`, `WARNCREATEGLOBAL`, `WARNNESTEDVAR`, `OCTAL_ZEROES`, hex `lastbase`, `PM_LEFT`/`PM_UPPER`, `PM_READONLY` in `C` & `C.UTF-8`): 0 differences vs `/usr/bin/zsh`.
- `Perf/check-scope-cleanup-module.py --aware --memcheck` & `--opaque --memcheck`: 8,736 checks passed, 0 Valgrind errors.
- `Perf/check-scalar-append-module.py --memcheck`: passed, 0 Valgrind errors.
- `Perf/check-scalar-index-module.py --memcheck`: 383,136 checks passed, 0 Valgrind errors.
- `Perf/check-hash-scan-module.py --memcheck`: 240,624 checks passed, 0 Valgrind errors.
- `Perf/check-hash-reentry-module.py --memcheck` (`r122`): passed, 0 Valgrind errors.
- `Perf/check-convfloat-loaders.py`: 7/7 matched.
- `Perf/check-diag-prefix.py`: all passed.
- `zjson` test suite: 14,237 (`C`) + 14,237 (`C.UTF-8`) = 28,474 checks, 0 failures.
- Upstream Zsh test suite (`make check`): 63 successful test scripts, 0 failures, 3 skipped.
