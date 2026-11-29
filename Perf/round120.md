# Round 120: Scalar Length Cache, Reverse-Tail Negative Indexing, Scalar Slices, and Simple Braced Defaults

## Motivation

Post-Round-119 Callgrind profiles (`.work/profile-r119/`) showed four closely related bottlenecks in parameter expansion and scalar indexing:

1. **Quadratic negative scalar indexing (`Src/params.c:getarg`)**: `coder-paste` (`14.48%` in `paramsubst`, `6.78%` in `getindex`) and `chat-paste` repeatedly sliced negative tails (`${INPUT_PASTE_BUF[-6,-1]}`, `${INPUT_PASTE_BUF[1,-7]}`). Each negative index called `MB_METASTRLEN(s)` and then walked forward from byte 0 a second time, making incremental paste-buffer tail checks $O(N^2)$ and bypassing `try_simple_paramsubst()`.
2. **Repeated `${#var}` scans (`Src/params.c:psh_fast_param_len`)**: `fetch-encode` spent `4.54%` (`7.77M Ir`, including `6.31M Ir` in `ztrlen` → `__strchr_avx2`) scanning the same unmodified scalar 16,488 times in `for (( i=1; i <= ${#text}; ++i ))`.
3. **Braced positional/named defaults (`Src/subst.c:try_simple_paramsubst`)**: `local ch="${1:-}" key="${2:-}"` (20,000+ calls in `coder-paste`/`chat-paste`) and `${4:-1}` / `${_zjson_depth:-0}` (in `zjson`) missed `try_simple_paramsubst()` and fell through to `paramsubst()` → `fetchvalue()` → `multsub()`.
4. **Out-of-line `psh_paramtab_is_standard()` calls**: called on every fast parameter lookup across `Src/subst.c` and `Src/math.c` (`4.03M Ir` on `zjson`, `2.24M Ir` on `coder-paste`, `1.90M Ir` on `coder-wide-layout`).

## Changes

- **`Src/params.c`**:
  - Extended `struct scalar_index_cursor` (`scalar_index_cache[8]`, +128 B BSS total: `384 B → 512 B`) with `char_len`, `byte_len`, and `has_len`, preserving length metadata across cursor updates on the same unmodified `(pm, str, mb, gen)` and invalidating on all existing scalar mutation/unset/free/`getsparam` hooks.
  - Added `scalar_step_back()`: $O(|r|)$ reverse walk from `s + slen` (exact for all metafied bytes including `Meta` pairs in `!mb` mode, and pure-ASCII non-`Meta` tail walk with forward fallback in UTF-8 `mb` mode; relies on `Meta` (`0x83`) never appearing as the second byte of a `Meta` escape).
  - Updated `getarg()` (`r < 0`) to use `scalar_step_back()` and cached scalar lengths before falling back to the forward multibyte walk.
  - Updated `psh_fast_param_len()` to hit cached `char_len` inline in $O(1)$.
  - Extended `psh_fast_param_elem()` to support negative indices for both `PM_ARRAY` (reusing `array_length_full()`) and `PM_SCALAR` (using `scalar_step_back()`), preserving `NO_UNSET` error semantics for out-of-bounds array indices.
  - Added `psh_fast_param_slice()` for scalar slices `${var[idx1,idx2]}` / `$var[idx1,idx2]` across all four sign combinations (`[a,b]`, `[-a,-b]`, `[a,-b]`, `[-a,b]`), with $O(|idx|)$ tail handling and single-pass `scalar_index_cache` reuse.
  - Exported `GetNodeFunc psh_std_getparamnode = getparamnode;` so `Src/subst.c` and `Src/math.c` can inline the standard-`paramtab` check.
- **`Src/subst.c`**:
  - Extended `try_simple_paramsubst()` with signed/negative subscripts, scalar slices `[idx1,idx2]`, and simple braced default/alternate expansions (`${1:-lit}`, `${1-lit}`, `${1:+lit}`, `${1+lit}`, `${var:-lit}`, `${var-lit}`, `${var:+lit}`, `${var+lit}` for empty or plain safe ASCII literals with no tokens/globs/expansions).
  - Marked `subst_lookup_param`, `subst_format_zlong`, and `subst_parse_sub_idx` always-inline under GCC after `r120` profiling showed GCC stopped inlining them once `try_simple_paramsubst()` grew.
- **`Src/math.c`**:
  - Inlined the 3 `psh_paramtab_is_standard()` checks using `psh_std_getparamnode`.

## Ablation Note (`r120` vs `r120b`)

- **`r120` (initial)**: Cut `coder-paste` by `~9–10%` (`1.11×`) and `chat-paste` by `~6%` (`1.06×`), but regressed `coder-wide-layout` (`+2.0%/+2.3%`), `chat-wide-layout` (`+1.4%/+2.1%`), and `fetch-encode` (`+0.6%/+1.6%`). Callgrind diff showed GCC had stopped inlining `subst_lookup_param` (`+1.02M Ir` on `cwide`, `+0.76M Ir` on `fetch2`) and `subst_parse_sub_idx` (`+2.72M Ir` on `cwide`, `+0.71M Ir` on `fetch2`), while `scalar_walk_forward` added an extra call + `queue_signals()` pair (`+0.55M Ir` on `fetch2`).
- **`r120b` (accepted)**: Kept the hot cache-hit path inline in `psh_fast_param_len()` and the positive scalar walk inline in `psh_fast_param_elem()`, marked `subst_lookup_param`/`subst_parse_sub_idx` always-inline, and inlined `psh_paramtab_is_standard()` in `Src/math.c`. Cut `fetch2` from `89.01M → 85.48M Ir` (`-3.97%`) and `cwide` from `352.91M → 352.24M Ir`, flipping all three workloads to clear wins.

## Benchmarks (`r119` → `r120b`, 9 samples, CPU 13, identical state hashes)

| Workload | Forward (`r119 → r120b`) | Reverse (`r120b → r119`) | Speedup |
|---|---:|---:|---:|
| `zcoder.zsh/coder-paste` | `67.953 → 60.996 ms` (`-10.2%`) | `60.920 → 67.474 ms` (`-9.7%`) | **1.11×** |
| `zchat.zsh/chat-paste` | `114.185 → 107.039 ms` (`-6.3%`) | `107.482 → 114.305 ms` (`-6.0%`) | **1.07×** |
| `z3dfx.drawing/drawing-binning` | `7.377 → 7.228 ms` (`-2.0%`) | `7.255 → 7.380 ms` (`-1.7%`) | **1.02×** |
| `zchat.zsh/chat-wide-layout` | `38.843 → 38.162 ms` (`-1.8%`) | `38.254 → 38.872 ms` (`-1.6%`) | **1.02×** |
| `zcoder.zsh/coder-wide-layout` | `38.620 → 38.011 ms` (`-1.6%`) | `38.463 → 38.818 ms` (`-0.9%`) | **1.01–1.02×** |
| `zfetch/fetch-encode` | `7.569 → 7.450 ms` (`-1.6%`) | `7.476 → 7.539 ms` (`-0.8%`) | **1.01–1.02×** |
| `endgame/endgame-world` | `12.544 → 12.382 ms` (`-1.3%`) | `12.479 → 12.556 ms` (`-0.6%`) | **1.01×** |
| `z3dfx/shooter-step` | `7.526 → 7.398 ms` (`-1.7%`) | `7.460 → 7.641 ms` (`-2.4%`) | **1.02×** |
| `z3dfx.agy/shooter-step` | `7.524 → 7.455 ms` (`-0.9%`) | `7.450 → 7.498 ms` (`-0.6%`) | **1.01×** |
| `z3dfx.grok/shooter-step` | `7.476 → 7.394 ms` (`-1.1%`) | `7.464 → 7.539 ms` (`-1.0%`) | **1.01×** |
| `zcoder.zsh/coder-skill-fold` | `8.591 → 8.472 ms` (`-1.4%`) | `8.622 → 8.686 ms` (`-0.7%`) | **1.01×** |
| `zchat.zsh/chat-layout` | `4.446 → 4.406 ms` (`-0.9%`) | `4.409 → 4.458 ms` (`-1.1%`) | **1.01×** |
| `zjson` | `51.136 → 50.784 ms` (`-0.7%`) | `50.624 → 50.939 ms` (`-0.6%`) | **1.01×** |
| `z3dfx.mario/mario-race` | `12.530 → 12.574 ms` (`+0.4%`) | `12.571 → 12.639 ms` (`-0.5%`) | **1.00×** |
| `zcoder.zsh/coder-layout` | `4.439 → 4.435 ms` (`-0.1%`) | `4.418 → 4.424 ms` (`-0.1%`) | **1.00×** |

## Footprint & Verification

- Binary size (`size`): `.text` `880,240 → 893,534` (+13.3 KiB), `.data` `25,736 → 25,768` (+32 B), `.bss` `188,128 → 188,256` (+128 B).
- Differential torture test (ASCII, UTF-8 `界`/`λ`/`🚀`, embedded NULs, raw Meta bytes `0x83..0xa0`, 8-byte boundary Meta escapes, mutations, `NO_UNSET`, `KSHARRAYS`, `KSHZEROSUBSCRIPT`, `SHWORDSPLIT`, `GLOBSUBST`, defaults/alternates in `C` and `C.UTF-8`): 0 differences vs `/usr/bin/zsh` (caught and fixed a signed-char `Meta` comparison bug in `scalar_step_back` before accepting).
- `Perf/check-scalar-index-module.py --memcheck`: 383,136 checks passed, 0 Valgrind errors.
- `Perf/substitution-compare.py`: 2,640 checks (`C` & `C.UTF-8`), 0 differences.
- `Perf/math-compare.py`: 15,300 checks (5 locales), 0 differences.
- Valgrind Memcheck on slice/negative/default torture script: 0 errors.
- Upstream Zsh test suite (`make check`): 63 successful test scripts, 0 failures, 3 skipped.
