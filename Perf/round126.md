# Round 126: Zero-Syscall `execpline()` Fast Path + Conditional `fflush()`

## Goal
Phase B1 of `Perf/roadmap-post-rc7.md`: eliminate per-command `rt_sigprocmask`
syscalls (`child_block()`/`child_unblock()`), `initjob()`/`freejob()` job-table
churn, `execcmd_exec()` boilerplate, and redundant `fflush(stdout)` /
`fflush(xtrerr)` calls on synchronous, non-piped, non-redirected shell
functions, builtins, and compound control-flow constructs.

## Changes
- `Src/zsh.h`: Added `#define BINF_NO_STDOUT (1<<20)`.
- `Src/builtin.c`:
  - Tagged pure non-output builtins (`[`, `:`, `break`, `bye`, `continue`,
    `exit`, `false`, `let`, `logout`, `return`, `shift`, `test`, `true`,
    `unset`) with `BINF_NO_STDOUT` (leaving `emulate` untagged because bare
    `emulate` writes the current emulation name to `stdout`, caught by the
    Oh My Zsh gate).
  - Added `int psh_builtin_no_stdout` set in `bin_typeset()` when
    `!OPT_ISSET(ops,'p') && !OPT_ISSET(ops,'m')` and cleared before any
    `paramtab->printnode()` call in `typeset_single()`.
- `Src/exec.c`:
  - Factored `build_typeset_assigns()` out of `execcmd_exec()`.
  - Guarded `fflush(xtrerr)` with `if (isset(XTRACE) || redir)` and
    `fflush(stdout)` with `if (!(hn->flags & BINF_NO_STDOUT) && !psh_builtin_no_stdout)`.
  - Added a zero-syscall fast path at the top of `execpline()` for synchronous,
    non-piped, non-redirected:
    1. `WC_SIMPLE` / `WC_TYPESET` calls to resolved shell functions (no
       function redirs, not `PM_UNDEFINED`) or non-prefix/non-job-control
       builtins, guarded by `wordcode_has_procsubst_n()` /
       `typeset_assigns_have_procsubst()`, preserving `lineno`, `pline_level`,
       `NOERREXIT_UNTIL_EXEC`, `setunderscore()`, `pipestats[0]`, and
       `POSIXBUILTINS` `BINF_PSPECIAL` error exit semantics.
    2. Compound control-flow constructs (`WC_IF`, `WC_CASE`, `WC_FOR`,
       `WC_WHILE`, `WC_REPEAT`, `WC_CURSH`, `WC_TRY`, `WC_COND`, `WC_ARITH`)
       when `!last1 && (!jobbing || sfcontext >= SFC_SIGNAL)`.

## Syscall & Binary Footprint (`size`)
- `rt_sigprocmask` syscalls on 50× `zjson_parse`: **`45,965 → 5,255` (−88.6%)**.
- `rt_sigprocmask` syscalls in 100-iteration loops (`for`/`if`/`case`/`[[ ]]`/`{ }`/`f`): **`322–622 → 22`** (0 syscalls per iteration; 22 is process startup).
- Binary `size`:
  - `r125`: `.text = 910,118 B`, `.data = 25,752 B`, `.bss = 88,704 B`
  - `r126`: `.text = 914,115 B` (+3,997 B), `.data = 25,752 B`, `.bss = 88,704 B` (+0 B)

## Customer & Application Benchmarks (`--cpu 13`, 9 samples, forward + reverse)
All 19 workloads produced **identical final state hashes**.

| Workload | `r125` (ms) | `r126` (ms) | Forward | Reverse (`r125/r126`) |
|---|---:|---:|---:|---:|
| `zcoder.zsh/coder-paste` | 57.785 | **30.530** | **1.89×** | **1.89×** |
| `zchat.zsh/chat-paste` | 103.210 | **55.672** | **1.85×** | **1.85×** |
| `zfetch/fetch-encode` | 6.702 | **3.983** | **1.68×** | **1.67×** |
| `zjson` | 49.397 | **30.060** | **1.64×** | **1.66×** |
| `zjson-object` | 113.681 | **70.501** | **1.61×** | **1.62×** |
| `zjson-array` | 52.852 | **32.734** | **1.61×** | **1.61×** |
| `zcoder.zsh/coder-wide-layout` | 33.777 | **24.042** | **1.40×** | **1.40×** |
| `zchat.zsh/chat-wide-layout` | 33.817 | **24.105** | **1.40×** | **1.40×** |
| `zjson-encode-object` | 170.695 | **122.636** | **1.39×** | **1.40×** |
| `zjson-encode-array` | 141.133 | **102.750** | **1.37×** | **1.34×** |
| `zcoder.zsh/coder-skill-fold` | 8.183 | **6.204** | **1.32×** | **1.32×** |
| `z3dfx.grok/shooter-step` | 7.411 | **5.662** | **1.31×** | **1.31×** |
| `z3dfx/shooter-step` | 7.365 | **5.671** | **1.30×** | **1.30×** |
| `z3dfx.agy/shooter-step` | 7.374 | **5.703** | **1.29×** | **1.30×** |
| `z3dfx.mario/mario-race` | 12.359 | **11.774** | **1.05×** | **1.06×** |
| `zcoder.zsh/coder-layout` | 3.951 | **3.812** | **1.04×** | **1.04×** |
| `zchat.zsh/chat-layout` | 3.972 | **3.833** | **1.04×** | **1.03×** |
| `z3dfx.drawing/drawing-binning` | 7.208 | **7.195** | **1.00×** | **1.00×** |
| `endgame/endgame-world` | 11.729 | 11.993 | 0.98× | 0.98× |

## Verification
- **Native loader gate (`Perf/check-convfloat-loaders.py`):** 7/7 passed.
- **Oh My Zsh gate (`Packaging/check-ohmyzsh.py`):** 24/24 sessions passed unchanged.
- **Valgrind Memcheck (`Perf/compiler-training.zsh`):** 0 errors.
- **Upstream Zsh `make check`:** 62/63 passed, 3 skipped, 1 classified diagnostic-wording diff in `A05execution.ztst` (`'wait' exit status and warning for unknown ID`: `no current job`/`no previous job` instead of `%%: no such job`, exit status `127` unchanged; documented in `COMPATIBILITY.md` with exact reproducer). All interactive job-control tests (`W02jobs.ztst`, `W03jobparameters.ztst`) and all ZLE/completion tests (`X02`–`Y03`) passed.
