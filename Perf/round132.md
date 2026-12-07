# Round 132: Math VM Direct `Param *` Slot Caching & Computed-Goto Threaded Dispatch

## Goal
Phase C3 of `Perf/roadmap-post-rc7.md`: eliminate per-evaluation parameter
hash lookups and attribute validation inside `mbc_exec_vm()` and
`mbc_exec_vm_mixed()`, and replace the central `switch` dispatch loop in
`mbc_exec_vm()` with sentinel-terminated computed-goto threaded dispatch.

## Changes
- `Src/hashtable.c`, `Src/params.c`, `Src/builtin.c`:
  - Added `unsigned long psh_param_struct_gen = 1`, incremented on every
    structural/attribute mutation to `realparamtab` (`addhashnode2`,
    `removehashnode`, `emptyhashtable`, `unsetparam_pm`, `scanendscope`,
    `typeset_single`).
- `Src/math.c`:
  - Extended `struct mbc_site_entry` (lazy-allocated via `psh_lazy_calloc`,
    0 B static `.bss`) with `param_gen`, `param_level`, `param_mode`, and
    `Param pms[MBC_MAX_VARS]`.
  - On hit (`se->param_gen == psh_param_struct_gen && se->param_level ==
    locallevel && se->param_mode == mode && !isset(WARNNESTEDVAR) &&
    !isset(KSHARRAYS)`), both `mbc_exec_vm()` and `mbc_exec_vm_mixed()`
    borrow `se->pms` directly, skipping `pms[]` zeroing, `mbc_lookup_param()`,
    `mbc_is_writable_int()`/`mbc_is_writable_num()`, and
    `mbc_get_readable_arr()`.
  - Appended sentinel `MBC_HALT = 0` to compiled bytecode streams
    (`ops[MBC_*_OPS + 1]`) and replaced the `while (pc < nops) switch (...)`
    loop in `mbc_exec_vm()` with pointer-threaded computed-goto dispatch
    (`goto *jt[ins >> 8]`).

## Binary Footprint (`size`)
- `r131`: `.text = 938,411 B`, `.data = 25,752 B`, `.bss = 88,928 B`
- `r132`: `.text = 940,102 B` (+1,691 B), `.data = 25,752 B`, `.bss = 88,928 B` (+0 B)

## Customer Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All workloads produced **identical final state hashes**.

| Workload | `r131` (ms) | `r132` (ms) | Forward | Reverse (`r131/r132`) |
|---|---:|---:|---:|---:|
| `endgame/endgame-world` | 12.029 | **10.962** | **1.10×** | **1.10×** |
| `zchat.zsh/chat-wide-layout` | 24.402 | **22.473** | **1.09×** | **1.08×** |
| `zcoder.zsh/coder-wide-layout` | 24.288 | **22.589** | **1.08×** | **1.07×** |
| `z3dfx.drawing/drawing-binning` | 4.647 | **4.409** | **1.05×** | **1.05×** |
| `zfetch/fetch-encode` | 3.840 | **3.698** | **1.04×** | **1.04×** |
| `z3dfx.mario/mario-race` | 8.959 | **8.714** | **1.03×** | **1.02×** |
| `z3dfx/shooter-step` | 5.106 | **5.027** | **1.02×** | **1.01×** |
| `z3dfx.grok/shooter-step` | 5.128 | **5.033** | **1.02×** | **1.01×** |
| `zchat.zsh/chat-layout` | 3.860 | **3.809** | **1.01×** | **1.02×** |
| `zcoder.zsh/coder-layout` | 3.843 | **3.810** | **1.01×** | **1.01×** |

## Verification
- **Differential check (shadowing at deeper `locallevel`, `unset`, `typeset -F` type switch, `readonly` write error on cached site):** exact match against pristine Zsh 5.9.2.
- **Valgrind Memcheck (`Perf/compiler-training.zsh`):** 0 errors.
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Upstream Zsh tests (`C01arith`, `V03mathfunc`, `Z02zmathfunc`, `B02typeset`, `D04parameter`):** 5/5 passed, 0 failures.
