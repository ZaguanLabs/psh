# Post-rc7 Optimization Campaign Summary (Rounds 123–136 + PGO-LTO)

**Staged Release:** `1.0.0-rc7-0e735ee907bc` (`Packaging/build.py --optimization pgo-lto`, `installed_shell_sha256`: `a0540c4464301eae8002776c3b344d597a5fb010f7d92d6af797702cad97d2ea`)

## Rounds Executed
- **Round 123 ([round123.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round123.md)):** `-Wl,--as-needed`, `-ffunction-sections -fdata-sections -Wl,--gc-sections`, O(1) `!*left` in `Src/cond.c`, 8 KiB SWAR `readoutput_sized()` with `fstat` sizing in `Src/exec.c`.
- **Round 124 ([round124.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round124.md)):** Pre-sized `realparamtab`, single-pass ASCII environment import (`createparamtable`), fast `add_autoparam()`.
- **Round 125 ([round125.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round125.md)):** Lazy-allocated math & pattern caches (`-53.4%` static `.bss`), extended PGO training script (`Perf/compiler-training.zsh`).
- **Round 126 ([round126.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round126.md)):** `BINF_NO_STDOUT` + zero-syscall `execpline()` fast path for synchronous builtins/functions/compound control-flow (`-88.6%` `rt_sigprocmask`).
- **Round 127 ([round127.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round127.md)):** Generation-guarded 512-entry command inline cache (`psh_cmd_ic`), inline zero-alloc `return`/`break`/`continue`/`:`/`true`/`false`, stack `LinkList` for `argc <= 8`.
- **Round 128 ([round128.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round128.md)):** Direct `WC_TYPESET` `local [-i|-a|-A]` executor bypassing `Asgment` lists, option parsing, and `bin_typeset`.
- **Round 129 ([round129.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round129.md)):** Stack `funcsave` with copy-on-write `opts[]`, 16-slot pooled heap `pparams`, borrowed `argzero`, O(1) `zsh_eval_context_depth`, inline trap/pattern-disable guards.
- **Round 130 ([round130.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round130.md)):** Shared zero-copy `psh_peek_word_value()` across `evalcond()`, `addvars()` (`psh_fast_assign_word()`), and `psh_exec_fast_local()`.
- **Round 131 ([round131.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round131.md)):** Math VM array reads (`MBC_LOAD_ARR`), builtin C math functions (`MBC_CALL_FUNC`), atomic write-rollback buffers for multi-write `?:`/`/` expressions, `convfloat()` `LC_NUMERIC` fast check.
- **Round 132 ([round132.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round132.md)):** Per-site `Param` pointer caching (`psh_param_struct_gen`) and pointer-threaded computed-goto dispatch in `mbc_exec_vm()`.
- **Round 133 ([round133.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round133.md)):** Lazy geometric-growth owned scalar & array-element `+=` (`psh_scalar_caps`, `psh_elem_caps`), O(1) ASCII `${#var}`, direct in-bounds `arr[idx]=`/`+=`, zero-copy `addvars()` append.
- **Round 134 ([round134.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round134.md)):** No-fork pure-builtin command substitution for `$(emulate)`, `$(pwd [-L|-P|-r])`, `$(echo/print/printf ...)` via `open_memstream()` (**0 forks**, **45×–72×** speedup).
- **Round 135 ([round135.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round135.md)):** Zero-copy `${1:-def}`/`${var:-def}`, `$'...'` ANSI-C literals, O(1) `${var[-K,-1]}` ASCII slices, and literal `execcase()` matching.
- **Round 136 ([round136.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/Perf/round136.md)):** `$arr[var±const]` in `try_simple_paramsubst()`, single-pass double-quoted `$var`/`$arr[expr]`/`$((expr))` template builder (`psh_try_fast_dquote_interp()`), fast integer `arithsubst()`, and `execcase()` short-string buffer fix.

## Final Head-to-Head Benchmarks (CPU 13, 7 samples, identical state hashes)

| Workload | Pristine Zsh 5.9.2 | `v1.0.0-rc7` (`r122`) | Final `psh` (`r136-pgo`) | vs `v1.0.0-rc7` | vs Zsh 5.9.2 |
|---|---:|---:|---:|---:|---:|
| `zcoder.zsh/coder-paste` | 138.89 ms | 58.45 ms | **12.80 ms** | **4.55×** | **10.86×** |
| `zfetch/fetch-encode` | 26.91 ms | 6.81 ms | **2.94 ms** | **2.30×** | **9.14×** |
| `z3dfx.drawing/drawing-binning` | 17.68 ms | 7.16 ms | **1.99 ms** | **3.58×** | **8.90×** |
| `zchat.zsh/chat-paste` | 245.73 ms | 103.08 ms | **30.55 ms** | **3.38×** | **8.04×** |
| `zchat.zsh/chat-wide-layout` | 123.37 ms | 34.24 ms | **18.31 ms** | **1.86×** | **6.74×** |
| `zcoder.zsh/coder-wide-layout` | 122.71 ms | 34.27 ms | **18.39 ms** | **1.87×** | **6.67×** |
| `zjson` (full suite) | 120.58 ms | 49.78 ms | **19.30 ms** | **2.58×** | **6.25×** |
| `endgame/endgame-world` | 53.66 ms | 12.07 ms | **9.54 ms** | **1.27×** | **5.62×** |
| `zcoder.zsh/coder-skill-fold` | 20.62 ms | 8.08 ms | **4.53 ms** | **1.79×** | **4.55×** |
| `z3dfx.mario/mario-race` | 34.12 ms | 12.22 ms | **7.88 ms** | **1.56×** | **4.33×** |
| `z3dfx/shooter-step` | 17.26 ms | 7.33 ms | **4.59 ms** | **1.61×** | **3.76×** |
| `z3dfx.agy/shooter-step` | 17.14 ms | 7.32 ms | **4.56 ms** | **1.61×** | **3.76×** |
| `z3dfx.grok/shooter-step` | 17.21 ms | 7.33 ms | **4.56 ms** | **1.61×** | **3.77×** |
| `zcoder.zsh/coder-layout` | 6.84 ms | 3.99 ms | **3.27 ms** | **1.22×** | **2.09×** |
| `zchat.zsh/chat-layout` | 6.85 ms | 3.99 ms | **3.26 ms** | **1.22×** | **2.10×** |

## Startup, Memory & Binary Size

| Metric | Pristine Zsh 5.9.2 | `v1.0.0-rc7` (`r122`) | Final `psh` (`r136-pgo`) | Change vs `r122` | Change vs Zsh 5.9.2 |
|---|---:|---:|---:|---:|---:|
| Cold startup `Ir` (`-df -c ':'`) | 1,450,306 | 1,376,078 | **1,035,629** | **−24.7%** | **−28.6%** |
| Cold startup wall time (50×) | 45.65 ms | 45.60 ms | **42.82 ms** | **1.06×** | **1.07×** |
| Cold startup peak RSS | 3,516 KiB | 3,672 KiB | **3,288 KiB** | **−10.5%** | **−6.5%** |
| `$(< 8 MiB ASCII)` peak RSS | 52,672 KiB | 52,380 KiB | **27,844 KiB** | **−46.8%** | **−47.1%** |
| ELF `.text` (`readelf -S`) | 641,528 B | 710,360 B | **767,540 B** *(staged: 791,124 B)* | +57.2 KiB | +126.0 KiB |
| ELF `.bss` (`readelf -S`) | 79,040 B | 190,464 B | **89,008 B** *(staged: 88,912 B)* | **−53.3%** | +10.0 KiB |
| Linked shared libs (`ldd`) | 5 | 5 | **3** (`libtinfo`, `libm`, `libc`) | **−2 libs** | **−2 libs** |

## Verification Summary
- **Oh My Zsh:** 24/24 interactive sessions pass with 0 changes to OMZ or personal startup files (`r136` and `r136-pgo`).
- **Native loaders (`Perf/check-convfloat-loaders.py`):** 7/7 matched (`r136`, `r136-pgo`, staged `1.0.0-rc7-0e735ee907bc`).
- **Native scalar-append & append-prefix:** 100% pass (including Valgrind `--memcheck` 0 errors, 8,772/8,772 states).
- **Upstream Zsh test suite (`make check`):** 62/63 passed (3 skipped; only the classified `A05execution.ztst` `wait %%` diagnostic wording documented in [COMPATIBILITY.md](file:///home/stig/dev/challenge/zsh-perf/zsh-5.9.2/COMPATIBILITY.md), identical exit status `127`).
