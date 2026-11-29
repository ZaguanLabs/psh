# Round 121: Fast Array Reverse-Index Search, `(j::)` Joined Array Slices, and Full-Length Caching

## Motivation

Post-Round-119 Callgrind profiling of `zjson` (`2,248.9M Ir`) showed `paramsubst()` consuming `345.5M Ir` (`15.36%`), driven by:

1. **Forward array reverse-index search `${arr[(i)PAT]}` / `${arr[(ib:EXPR:)PAT]}` (`~245M Ir`, `10.9%`)**: each call ran `parse_subscript()` (`45.8M Ir`), `get_strarg()` (`12.4M Ir`), `mathevalarg()` (`9.7M Ir`), `parsestr()` (`18.0M Ir`), `singsub()` (`24.0M Ir`), `tokenize()` (`16.1M Ir`), `patcompile()` (`12.5M Ir`), `pattry()` (`21.4M Ir`), and `sprintf(buf, "%d", v->start)` (`17.1M Ir`) inside `getstrvalue()`.
2. **Empty-separator joined array slices `"${(j::)arr[e1,e2]}"` (`~50M Ir`, `2.2%`)**: ran `paramsubst()` → `getindex()` → 2× `getarg()` → `mathevalarg()` → `getarrvaluereadonly()` (temporary pointer array) → `sepjoin()` → `strcatsub()`.
3. **`array_length_full()` did not cache confirmed full lengths (`Src/params.c`)**: repeated length queries on owned arrays ≥ 64 elements re-scanned from the last prefix bound to the NULL terminator.

## Changes

- **`Src/params.c`**:
  - Updated `array_length_full()` to store confirmed full array lengths (`>= 64`) back into `array_lengths[slot]` when `queue_signal_level()` and `arr == pm->u.arr` (guarded by `array_length_owned(pm)` at call sites including `psh_fast_param_len()` and `psh_fast_param_elem()`).
  - Added `psh_fast_arr_revsearch_class()` for single-character ASCII bracket classes (128-bit bitmap test, 2 instructions/element for 1-byte ASCII entries, using `array_search_start()` to jump to `beg >= 64` without scanning past the match; positive pure-ASCII classes safely skip multi-byte/multi-char entries, while negated or POSIX-class scans fall back to `paramsubst()` on any non-1-byte-ASCII entry).
  - Added `psh_fast_arr_revsearch_lit()` for plain literal / `$var` needles without glob metacharacters (`strncmp` + terminator check so inline slices do not require NUL-termination).
  - Added `psh_fast_arr_join_prep()` for `${(j::)arr}` and `${(j::)arr[idx1,idx2]}`, jumping directly to positive slice starts via `array_search_start()` without calling `arrlen()`, and preserving Zsh's `getarrvalue_internal()` empty-slice semantics when a negative start index underflows past element 1.
  - Replaced `sprintf(buf, "%d", v->start); dupstring(buf);` in `getstrvalue()` (`VALFLAG_INV`) with inline decimal formatting into `dupstring_wlen()`.
- **`Src/subst.c`**:
  - Added `subst_parse_sub_expr()` supporting `lit | int_var` with optional `+N` / `-N`.
  - Added `noinline` helpers `try_simple_arr_revsearch()` and `try_simple_arr_join()` invoked only on `inbrace && (*sub == '(' || *sub == Inpar)` / `inbrace && (*s == '(' || *s == Inpar)` so the hot plain-parameter path in `try_simple_paramsubst()` pays zero register-pressure or inlining penalty.

## Ablation Note (`r121` vs `r121b`)

- **`r121` (initial)**: Cut `zjson` wall time by `~4.7%` (`52.363 → 49.748 ms/call`), but Callgrind on `application-workload.zsh zjson 3` revealed `2,200.0M Ir` with **`240.9M Ir` (`10.95%`)** unexpectedly spent in `arrlen()` because `psh_fast_arr_revsearch_*` and `psh_fast_arr_join_prep` unconditionally called `array_length_full()`, which did not cache full lengths.
- **`r121b` (accepted)**: Eliminated `arrlen()` calls from `psh_fast_arr_revsearch_*` and positive-index `psh_fast_arr_join_prep` (using `array_search_start()` + early exit on match) and cached full lengths in `array_length_full()`. Callgrind on `zjson 3` dropped from `2,248.9M Ir` (`r119`) → `2,200.0M Ir` (`r121`) → **`1,960.0M Ir` (`r121b`, `-12.85%`)**, doubling the `zjson` wall-time speedup to **1.11× (`-10.0%/-10.5%`)** and unlocking **1.07×** on `coder-layout` and `chat-layout`.

## Benchmarks (`r120b` → `r121b`, 9 samples, CPU 13, identical state hashes)

| Workload | Forward (`r120b → r121b`) | Reverse (`r121b → r120b`) | Speedup |
|---|---:|---:|---:|
| `zjson` | `50.893 → 45.792 ms` (`-10.0%`) | `45.813 → 51.164 ms` (`-10.5%`) | **1.11×** |
| `zcoder.zsh/coder-layout` | `4.431 → 4.146 ms` (`-6.4%`) | `4.173 → 4.481 ms` (`-6.9%`) | **1.07×** |
| `zchat.zsh/chat-layout` | `4.407 → 4.103 ms` (`-6.9%`) | `4.191 → 4.496 ms` (`-6.8%`) | **1.07×** |
| `endgame/endgame-world` | `12.465 → 12.278 ms` (`-1.5%`) | `12.140 → 12.374 ms` (`-1.9%`) | **1.02×** |
| `zfetch/fetch-encode` | `7.545 → 7.457 ms` (`-1.2%`) | `7.382 → 7.453 ms` (`-1.0%`) | **1.01×** |
| `zcoder.zsh/coder-skill-fold` | `8.621 → 8.556 ms` (`-0.8%`) | `8.546 → 8.610 ms` (`-0.7%`) | **1.01×** |
| `z3dfx/shooter-step` | `7.421 → 7.369 ms` (`-0.7%`) | `7.383 → 7.435 ms` (`-0.7%`) | **1.01×** |
| `z3dfx.grok/shooter-step` | `7.542 → 7.496 ms` (`-0.6%`) | `7.397 → 7.472 ms` (`-1.0%`) | **1.01×** |
| `zcoder.zsh/coder-paste` | `61.342 → 60.839 ms` (`-0.8%`) | `61.467 → 61.708 ms` (`-0.4%`) | **1.01×** |
| `zchat.zsh/chat-paste` | `108.346 → 108.535 ms` (`+0.2%`) | `108.746 → 109.299 ms` (`-0.5%`) | **1.00×** |
| `zcoder.zsh/coder-wide-layout` | `38.552 → 38.381 ms` (`-0.4%`) | `39.585 → 39.618 ms` (`-0.1%`) | **1.00×** |
| `zchat.zsh/chat-wide-layout` | `39.434 → 40.531 ms` (`+2.8%`) | `38.999 → 39.188 ms` (`-0.5%`) | **1.00×** |
| `z3dfx.agy/shooter-step` | `7.519 → 7.492 ms` (`-0.4%`) | `7.413 → 7.421 ms` (`-0.1%`) | **1.00×** |
| `z3dfx.drawing/drawing-binning` | `7.389 → 7.364 ms` (`-0.3%`) | `7.195 → 7.221 ms` (`-0.4%`) | **1.00×** |
| `z3dfx.mario/mario-race` | `12.538 → 12.804 ms` (`+2.1%`) | `12.624 → 12.560 ms` (`+0.5%`) | **0.99×** |

## Footprint & Verification

- Binary size (`size`): `.text` `893,534 → 902,999` (+9.5 KiB), `.data` `25,768 → 25,768` (**+0 B**), `.bss` `188,256 → 188,256` (**+0 B**).
- Differential torture test across `C`, `C.UTF-8`, and `fr_FR.UTF-8` (`multibyte` and `no_multibyte`, UTF-8 `界`, embedded NUL/Meta bytes, POSIX classes, backslash/quote escapes, `NO_UNSET`, `KSHARRAYS`, `KSHZEROSUBSCRIPT`, `SHWORDSPLIT`, `GLOBSUBST`, negative array slices): 0 differences vs `/usr/bin/zsh` (caught and fixed both `strncmp` non-NUL-terminated needle matching and negative array start underflow semantics before accepting).
- `zjson` test suite: 14,237 checks (`C`) + 14,237 checks (`C.UTF-8`) = 28,474 checks, 0 failures.
- `Perf/check-scalar-index-module.py --memcheck`: 383,136 checks passed, 0 Valgrind errors.
- `Perf/substitution-compare.py`: 2,640 checks (`C` & `C.UTF-8`), 0 differences.
- Valgrind Memcheck on reverse-search & `(j::)` torture script: 0 errors.
- Upstream Zsh test suite (`make check`): 63 successful test scripts, 0 failures, 3 skipped.
