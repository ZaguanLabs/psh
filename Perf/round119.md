# Round 119: Single-Pass `stringsubst()` Scan and `${#var}` / `$var[idx]` Fast Paths

## Motivation

Post-Round-117 Callgrind profiling showed `Src/subst.c:stringsubst()` and `paramsubst()` as the #1 hotspot across `zjson` (`9.14%` self / `27.4%` inclusive), `chat-paste` (`9.35%` self), `fetch-encode` (`13.35%` self), and `coder-wide-layout`:

1. **`stringsubst()` double-scanned every quoted word**: calling `strchr(str + 1, Inpar)` **708,427 times** in `zjson` (`~25M Ir`) looking for process substitutions (`<(...)`, `>(...)`, `=(...)`) that occurred 0 times, and then scanning the word a second time in the substitution loop.
2. **`try_simple_paramsubst()` missed `${#var}` and single-element `$var[idx]` / `${var[idx]}`**: expressions like `${#text}`, `char=$text[i]`, `"${ZJSON_CHARS[quote]}"`, and `${arr[i]}` fell all the way through into the 2,000-line `paramsubst()` → `fetchvalue()` → `getindex()` → `parse_subscript()` → `getarg()` → `mathevalarg()` → `getstrvalue()` → `strcatsub()` pipeline.
3. **`try_simple_paramsubst()` inner overhead**: compared parameter names byte-by-byte instead of `memcmp()` and called `strlen(fstr)` even on 0-byte and 1-byte (`Dnull`) tails.

## Changes

- **`Src/params.c`**:
  - Added `psh_fast_param_len(Param pm, zlong *out)` for `${#var}` on standard `PM_SCALAR` (`ztrlen` / `MB_METASTRLEN`), `PM_ARRAY` (O(1) cached `array_length_full`, guarded on `!isset(KSHARRAYS)`), and base-10 `PM_INTEGER`.
  - Added `psh_fast_param_elem(Param pm, zlong idx, const char **val_out, size_t *len_out)` for 1-based single-element `$var[idx]` / `${var[idx]}` (guarded on `!isset(KSHARRAYS)`, `idx >= 1`, and `NO_UNSET` fallback on out-of-bounds): reuses the O(1) `array_lengths[]` cache for `PM_ARRAY` and the Round 112 `scalar_index_cache[]` sequential cursor for `PM_SCALAR` (`NO_MULTIBYTE` or UTF-8 `MULTIBYTE`).
- **`Src/subst.c`**:
  - Replaced `try_simple_paramsubst()`'s byte-by-byte name loop with `subst_lookup_param()` (`memcmp`), added inline `0`/`1`-byte tail length check, and added fast paths for `${#var}` and `$var[idx]` / `${var[idx]}` / `"$var[idx]"` / `"${var[idx]}"` with positive integer literals or standard `PM_INTEGER` index variables.
  - Replaced `stringsubst()`'s two-pass `first_hi` + `strchr(str + 1, Inpar)` scan for `!errflag && !asssub` with a single-pass short-circuiting 4-byte ASCII scan that tracks `first_subst`, jumps directly to `proc_subst:` if `<(...)`/`>(...)`/`=(...)` is present, returns `node` immediately for substitution-free quoted/UTF-8 words, and otherwise jumps directly to `subst_loop:` skipping `strchr(Inpar)` completely.

## Memory & Binary Impact

- `.text`: `875,597 → 880,240 B` (`+4,643 B`).
- `.bss`: `188,128 → 188,128 B` (**`+0 B`**).
- Heap allocations: eliminates `fetchvalue`/`parse_subscript`/`getstrvalue` heap churn on hot scalar/array indexing and length lookups.

## Benchmarks (`r118c` `2e0b8ef` → `r119`, `-O2 -g`, CPU 13, 9 alternating samples)

| Workload | Forward (`r118c → r119`) | Reverse (`r118c → r119`) | State |
|---|---:|---:|---|
| `zfetch/fetch-encode` | `9.295 → 7.383 ms` (**−20.6% / 1.26×**) | `9.465 → 7.542 ms` (**−20.3% / 1.25×**) | identical |
| `zcoder.zsh/coder-wide-layout` | `41.002 → 37.892 ms` (**−7.6% / 1.08×**) | `41.150 → 38.161 ms` (**−7.3% / 1.08×**) | identical |
| `zchat.zsh/chat-wide-layout` | `41.120 → 38.287 ms` (**−6.9% / 1.07×**) | `41.254 → 38.247 ms` (**−7.3% / 1.08×**) | identical |
| `z3dfx.mario/mario-race` | `12.966 → 12.442 ms` (**−4.0% / 1.04×**) | `12.882 → 12.437 ms` (**−3.5% / 1.04×**) | identical |
| `zcoder.zsh/coder-paste` | `68.598 → 67.511 ms` (**−1.6%**) | `68.267 → 66.938 ms` (**−1.9%**) | identical |
| `zcoder.zsh/coder-layout` | `4.458 → 4.392 ms` (**−1.5%**) | `4.463 → 4.383 ms` (**−1.8%**) | identical |
| `zchat.zsh/chat-layout` | `4.458 → 4.373 ms` (**−1.9%**) | `4.467 → 4.403 ms` (**−1.4%**) | identical |
| `zjson` | `51.892 → 51.099 ms` (**−1.5%**) | `51.757 → 50.915 ms` (**−1.6%**) | identical |
| `endgame/endgame-world` | `12.463 → 12.393 ms` (**−0.6%**) | `12.482 → 12.328 ms` (**−1.2%**) | identical |
| `z3dfx/shooter-step` | `7.437 → 7.388 ms` (**−0.7%**) | `7.447 → 7.410 ms` (**−0.5%**) | identical |
| `z3dfx.agy/shooter-step` | `7.440 → 7.399 ms` (**−0.6%**) | `7.462 → 7.437 ms` (**−0.3%**) | identical |

## Verification

- `Perf/substitution-compare.py`: 1,320 `C` + 2,640 `C.UTF-8` checks, 0 differences.
- `Perf/check-scalar-index-module.py --memcheck`: 383,136/383,136 native scalar API checks passed under Valgrind Memcheck.
- 12/12 targeted raw-byte differential tests (`${#var}`, `$var[idx]`, UTF-8, `NO_MULTIBYTE`, `KSHARRAYS`, `NO_UNSET`, `SHWORDSPLIT`, `GLOBSUBST`, embedded NUL/`Meta`, `<(...)`) + Valgrind Memcheck (0 errors).
- `zjson` test suite: 14,237 `C` + 14,237 `C.UTF-8` = 28,474 checks, 0 failures.
- Upstream Zsh test suite (`make check`): **63/63 scripts passed, 0 failures, 3 skipped**.
