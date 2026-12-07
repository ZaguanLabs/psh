# Round 130: Zero-Copy `evalcond()` & Direct `WC_ASSIGN` Scalar/Int Fast Path

## Goal
Phase B5 of `Perf/roadmap-post-rc7.md` (completing Phase B): eliminate
`dupstring`/`prefork`/`paramsubst`/`untokenize`/`pattrycond` overhead in
`[[ -n / -z / == / != ]]` and eliminate `LinkList`/`prefork`/throwaway
`ztrdup`+`zsfree`/`assignsparam` overhead in plain `WC_ASSIGN` scalar and
integer assignments/appends and `local` initializers.

## Changes
- `Src/params.c`:
  - Added `psh_peek_word_value()` — zero-copy resolver for quoted plain
    literals (`'...'`, `"..."`, `""`) and simple scalar/integer/positional
    parameter references (`$v`, `"$v"`, `${v}`, `"${v}"`, `$1`–`$9`,
    `"$1"`–`"$9"`), honoring `UNSET`/`NOUNSET`, `Meta` escaping, and O(1)
    emptiness probing when `len_out == NULL`.
  - Added `psh_fast_local_commit_scalar_len()` accepting `(ptr, len)` directly.
  - Added `psh_fast_assign_word()` for `addvars()` — directly updates/appends
    existing mutable `PM_SCALAR` (`stdscalar_gsu`) and updates `PM_INTEGER`
    (`stdinteger_gsu`) with signal queueing, cursor invalidation, self-alias /
    self-append safety, and zero throwaway `ztrdup`+`zsfree` on `+=`.
- `Src/cond.c`:
  - Added zero-copy fast paths in `evalcond()` for `[[ -n ... ]]`,
    `[[ -z ... ]]`, and `[[ ... == / = / != ... ]]` (under `CASEMATCH`,
    respecting `GLOBSUBST` for unquoted RHS and treating quoted RHS as
    literal), bypassing `ecgetstr(EC_DUPTOK)`, `cond_subst()`, `untokenize()`,
    `patcompilecond()`, and `pattrycond()`.
- `Src/exec.c`:
  - Wired `psh_peek_word_value()` + `psh_fast_assign_word()` into `addvars()`
    for plain `WC_ASSIGN_SCALAR` assignments and `+=` appends.
  - Wired `psh_peek_word_value()` + `psh_fast_local_commit_scalar_len()` into
    `psh_exec_fast_local()` (snapshotting borrowed RHS bytes if a multi-var
    statement updates a same-level local in place).

## Binary Footprint (`size`)
- `r129`: `.text = 926,813 B`, `.data = 25,752 B`, `.bss = 88,928 B`
- `r130`: `.text = 933,953 B` (+7,140 B), `.data = 25,752 B`, `.bss = 88,928 B` (+0 B)

## Customer & Application Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All 19 workloads produced **identical final state hashes**.

| Workload | `r129` (ms) | `r130` (ms) | `r130` vs `r129` | Cumulative Phase B (`r130` vs `r125`) |
|---|---:|---:|---:|---:|
| `zcoder.zsh/coder-paste` | 25.262 | **21.606** | **1.17×** | **2.67×** |
| `zcoder.zsh/coder-skill-fold` | 5.898 | **5.359** | **1.10×** | **1.53×** |
| `zchat.zsh/chat-paste` | 49.449 | **45.772** | **1.08×** | **2.26×** |
| `zjson` | 27.333 | **25.347** | **1.08×** | **1.95×** |
| `zjson-array` | 31.068 | **29.127** | **1.07×** | **1.81×** |
| `zjson-object` | 63.530 | **60.111** | **1.06×** | **1.89×** |
| `zfetch/fetch-encode` | 3.984 | **3.777** | **1.05×** | **1.77×** |
| `zchat.zsh/chat-wide-layout` | 24.461 | **23.538** | **1.04×** | **1.44×** |
| `zcoder.zsh/coder-wide-layout` | 24.347 | **23.536** | **1.03×** | **1.44×** |
| `endgame/endgame-world` | 11.973 | **11.696** | **1.02×** | **1.00×** |
| `zchat.zsh/chat-layout` | 3.883 | **3.809** | **1.02×** | **1.04×** |
| `zcoder.zsh/coder-layout` | 3.854 | **3.816** | **1.01×** | **1.04×** |
| `zjson-encode-object` | 111.808 | **110.472** | **1.01×** | **1.55×** |
| `z3dfx.drawing/drawing-binning` | 7.170 | **7.138** | **1.00×** | **1.01×** |
| `z3dfx/shooter-step` | 5.411 | **5.422** | **1.00×** | **1.36×** |
| `zjson-encode-array` | 94.268 | **92.115** | **1.00×** | **1.53×** |
| `z3dfx.mario/mario-race` | 11.151 | **11.232** | 0.99× | **1.10×** |

## Verification
- **Differential check (27 cases: `-n`/`-z`/`==`/`!=`, `CASEMATCH`, `GLOBSUBST`, positional params, self-append `x+=$x`, same-level multi-local `local a=new b=$a`, UTF-8/Meta):** exact match against pristine Zsh 5.9.2.
- **Valgrind Memcheck (edge cases + `Perf/compiler-training.zsh`):** 0 errors.
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Full upstream Zsh `make check`:** 62/63 passed, 3 skipped, 1 classified diagnostic-wording diff in `A05execution.ztst` (`wait %%` from Round 126).
