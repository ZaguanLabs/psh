# Round 133 — Geometric-Growth Scalar & Array-Element `+=`, Direct `arr[idx]=`/`+=`, and O(1) `${#var}`

## Changes
- `Src/params.c`:
  - Added lazy-allocated 64-slot bounded side-tables `psh_scalar_caps` and `psh_elem_caps` (guarded by `#ifndef ZSH_MEM`, **+32 B** static `.bss` for pointers/generation/bitmask) tracking owned string length, allocated capacity, and plain-ASCII status for geometric-growth `+=` (`64 B` initial growth, doubling up to `4 MiB`, then `+4 MiB` steps).
  - Updated `invalidate_scalar_cursor()`, `invalidate_all_scalar_cursors()` (including `getsparam()` native loans), `invalidate_array_length()`, `arrgetfn()` (`PM_ARRAY_EXPOSED`), and all three in-place replacement loops in `setarrvalue_len()` to invalidate affected metadata entries; `psh_elem_cap_mask` (64-bit bitmask) keeps invalidation O(1) not-taken when no array element has used `+=`.
  - Updated `psh_fast_assign_word()` and `assignsparam()` scalar `ASSPM_AUGMENT` to use `psh_append_scalar_owned()` (with safe self-append overlap handling via `memmove` / fresh allocation) and `psh_record_scalar_exact()` on empty-to-nonempty append (zero wasted bytes on one-shot appends).
  - Updated `psh_fast_param_len()` to return cached `sc->len` in O(1) when `sc->ascii` is set under byte mode or UTF-8 `MULTIBYTE`.
  - Added `psh_parse_fast_arr_idx()`, `psh_try_fast_arr_assign()`, and `psh_fast_append_word()` for direct 1-based in-bounds `PM_ARRAY` element `=` and `+=` (`bins[t]+="..."`, `arr[1]+=...`) bypassing `isident()`, `getvalue()`, `getindex()`, `mathevalarg()`, and `setarrvalue()`.
- `Src/exec.c`:
  - In `addvars()` after `prefork()`, routed non-export, non-xtrace `WC_ASSIGN_INC` directly through `psh_fast_append_word()` before `ztrdup(u)`, eliminating throwaway `ztrdup()` + `zsfree()` on every `+=` whose RHS required expansion.

## Verification
- `Perf/check-scalar-append-module.py --memcheck` vs pristine Zsh 5.9.2: **passed=True** (0 Valgrind errors).
- `Perf/check-append-prefix.py` vs pristine Zsh 5.9.2: **8,772/8,772 states matched** (`C`/`C.UTF-8` × `zsh`/`ksh`/`sh`).
- `Perf/check-convfloat-loaders.py`: **7/7 matched**.
- `Packaging/check-ohmyzsh.py`: **24/24 Oh My Zsh interactive sessions matched**; source files unchanged.
- Upstream Zsh tests (`A06assign`, `B02typeset`, `D04parameter`): **3/3 passed**.
- Differential + Valgrind Memcheck (2k scalar append, self-append across reallocs, UTF-8 multibyte & Meta/NUL `${#var}`, out-of-bounds array grow + 200× `bins[k]+=`, `typeset -Ua` unique array, scalar subscript, `KSHARRAYS`, readonly): **exact match, 0 Valgrind errors**.

## Benchmarks (`r132` vs `r133`, CPU 13, 9 samples, forward + reverse, identical state hashes)

### Customer Workloads
| Workload | `r132` (ms) | `r133` (ms) | Speedup (fwd) | Speedup (rev) |
|---|---:|---:|---:|---:|
| `z3dfx.drawing/drawing-binning` | 4.413 | **3.990** | **1.11×** | **1.10×** |
| `zcoder.zsh/coder-paste` | 22.183 | **21.735** | **1.02×** | **1.02×** |
| `zcoder.zsh/coder-wide-layout` | 22.577 | **22.190** | **1.02×** | **1.02×** |
| `zchat.zsh/chat-wide-layout` | 22.519 | **22.119** | **1.02×** | **1.02×** |
| `zcoder.zsh/coder-skill-fold` | 5.467 | **5.425** | **1.01×** | **1.01×** |
| `zjson` | 25.602 | 25.595 | 1.00× | — |
| `endgame/endgame-world` | 10.988 | 11.131 | 0.99× | 0.99× |
| `zfetch/fetch-encode` | 3.714 | 3.808 | 0.98× (`-1.20% Ir`) | 0.97× |

*(Note: Callgrind on `zfetch/fetch-encode` confirmed `r133` executes 1.20% fewer instructions (`64,014,120 → 63,248,868 Ir`, removing `__strlen_avx2` from the top 10); the small un-PGO'd wall-time wobble is code-layout alignment in `-O2 -g`.)*

### O(N) Append Scaling & RSS (CPU 13, median of 5)
| Workload | Pristine Zsh 5.9.2 | `r132` | `r133` | vs `r132` | vs Zsh 5.9.2 |
|---|---:|---:|---:|---:|---:|
| `scalar-append-20k` (`s+=abcd`) | 33.58 ms (3876 KiB) | 9.41 ms (3388 KiB) | **3.70 ms** (3648 KiB) | **2.54×** | **9.08×** |
| `scalar-append+len-10k` (`s+=a; ((n+=${#s}))`) | 51.68 ms (3428 KiB) | 8.48 ms (3652 KiB) | **6.40 ms** (3376 KiB) | **1.33×** | **8.08×** |
| `arr-elem-append-10k` (`a[1]+=abcd`) | 13.40 ms (3612 KiB) | 9.22 ms (3808 KiB) | **3.27 ms** (3628 KiB) | **2.82×** | **4.10×** |
| `arr-elem-varidx-5k` (`b[t]+="$i "`) | 7.15 ms (3424 KiB) | 4.46 ms (3384 KiB) | **2.34 ms** (3644 KiB) | **1.91×** | **3.06×** |

## Binary Size (`size`, unstripped `-O2 -g`)
- `r132`: `.text = 940,102 B`, `.data = 25,752 B`, `.bss = 88,928 B`
- `r133`: `.text = 948,281 B` (`+8,179 B`), `.data = 25,752 B`, `.bss = 88,960 B` (`+32 B`)
