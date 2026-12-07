# Round 127: Wordcode Command Inline Cache, Inline Control Builtins & Stack `LinkList`

## Goal
Phase B2 of `Perf/roadmap-post-rc7.md`: eliminate repeated `shfunctab` /
`builtintab` hash lookups, process-substitution scans, `LinkList`/`LinkNode`
heap allocations, and `execbuiltin()` option-parsing overhead on hot
`WC_SIMPLE` / `WC_TYPESET` call sites inside `execpline()`.

## Changes
- `Src/hashtable.c`, `Src/builtin.c`, `Src/exec.c`:
  - Added `unsigned long psh_cmdtab_gen` incremented on every mutation to
    `shfunctab` or `builtintab` (`addhashnode2`, `removehashnode`,
    `disablehashnode`, `enablehashnode`, `disableshfuncnode`,
    `enableshfuncnode`, `emptyhashtable`, `bin_functions`, `loadautofn`).
- `Src/exec.c`:
  - Added a lazy-allocated 512-entry direct-mapped command inline cache
    (`psh_cmd_ic`, allocated via `calloc()` on first use so static `.bss`
    grows by only 32 B for the pointer/alignment) keyed by
    `(cmdpc, psh_eprog_gen, psh_cmdtab_gen)` for permanent `Eprog`s.
  - Cached resolved `HashNode`, shfunc/builtin kind, absence of process
    substitutions, absence of word tokens (`PSH_CMD_IC_NO_TOKENS`), and
    pre-parsed inline builtin flags for `return [nonneg-int]`, `break`,
    `continue`, `:`, `true`, and `false`.
  - Executed cached `return [N]` (when `(locallevel || sourcelevel) &&
    trap_state != TRAP_STATE_PRIMED`), `break`/`continue` (when `loops > 0`),
    `:`, `true`, and `false` inline in `execpline()` with zero `LinkList`
    or `execbuiltin()` option-struct allocation.
  - Added `psh_ecgetlist_stack()` to construct `args` for `argc <= 8`
    directly on the stack (`union linkroot` + `struct linknode[8]` +
    `char shortbuf[8][4]`), borrowing immutable string-table literals for
    `is_shfunc && !esprefork` without `dupstring()`.

## Binary Footprint (`size`)
- `r126`: `.text = 914,115 B`, `.data = 25,752 B`, `.bss = 88,704 B`
- `r127`: `.text = 916,376 B` (+2,261 B), `.data = 25,752 B`, `.bss = 88,736 B` (+32 B)

## Customer & Application Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All 19 workloads produced **identical final state hashes**.

| Workload | `r126` (ms) | `r127` (ms) | `r127` vs `r126` | Cumulative vs `r125` |
|---|---:|---:|---:|---:|
| `zcoder.zsh/coder-paste` | 30.548 | **28.067** | **1.09×** | **2.06×** |
| `zjson-encode-object` | 127.291 | **118.205** | **1.08×** | **1.44×** |
| `zjson-encode-array` | 103.911 | **98.393** | **1.06×** | **1.43×** |
| `zchat.zsh/chat-paste` | 55.584 | **52.196** | **1.06×** | **1.98×** |
| `zjson` | 30.143 | **28.523** | **1.06×** | **1.73×** |
| `zjson-object` | 70.876 | **67.470** | **1.05×** | **1.69×** |
| `zjson-array` | 32.789 | **31.210** | **1.05×** | **1.69×** |
| `z3dfx.mario/mario-race` | 11.626 | **11.063** | **1.05×** | **1.12×** |
| `zcoder.zsh/coder-skill-fold` | 6.157 | **5.968** | **1.03×** | **1.37×** |
| `z3dfx.drawing/drawing-binning` | 7.239 | **7.118** | **1.02×** | **1.01×** |
| `endgame/endgame-world` | 11.971 | 11.984 | 1.00× | 0.98× |
| `z3dfx/shooter-step` | 5.689 | 5.722 | 0.99× | 1.29× |
| `zcoder.zsh/coder-wide-layout` | 24.052 | 24.277 | 0.99× | 1.39× |
| `zchat.zsh/chat-wide-layout` | 23.988 | 24.227 | 0.99× | 1.40× |
| `zcoder.zsh/coder-layout` | 3.827 | 3.861 | 0.99× | 1.02× |
| `zchat.zsh/chat-layout` | 3.843 | 3.988 | 0.96× | 1.00× |
| `zfetch/fetch-encode` | 3.960 | 4.136 | 0.96× | 1.62× |

## Verification
- **Differential check (function redefinition, `disable -f`, `unfunction`, `return`/`break`/`continue`/`:`/`true`/`false`, `$_`):** exact match against pristine Zsh 5.9.2.
- **Valgrind Memcheck (`Perf/compiler-training.zsh`):** 0 errors.
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Upstream Zsh `A–E` + `W` test suite (`TESTNUM='[ABCDEW]'`):** 40/41 passed (only the classified `A05execution.ztst` `wait %%` diagnostic-wording diff from Round 126).
