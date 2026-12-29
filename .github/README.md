# psh — Performance SHell

A Zsh 5.9.2 performance fork for people who do substantial work inside the shell.

psh grew out of Zsh applications: editors, chat clients, terminal interfaces and
graphics experiments. It targets repeated interpreter work in those programs
while preserving existing Zsh behavior by default. The current stable release
is **1.0.0**, with bundled `pshd` (`psh/pshd`, protocol v5), opt-in `psh/json`,
`psh/toml`, `psh/sqlite`, `psh/util`, and `psh/prof` modules, and seven companion projects.

[Release notes](../Releases/1.0.0.md) ·
[Compatibility](../COMPATIBILITY.md) ·
[Installation](../Packaging/README.md) ·
[Pshd runtime](../Pshd/README.md) ·
[Performance evidence](../Perf/README.md)

## Try the source release

Download the attached `psh-1.0.0.tar.xz` from
[Releases](https://github.com/ZaguanLabs/psh/releases). It includes the verified
upstream sources and inlined submodules needed by the build tools, so no Git
checkout is required.

```sh
tar -xf psh-1.0.0.tar.xz
cd psh-1.0.0
python3 Perf/build.py --which candidate --profile release
./psh --version
./psh -f
```

This core trial builds and runs in the extracted directory. It does not install
a system shell, change your login shell or edit your startup files. Core builds
retain debugger symbols; the full packaging workflow splits them into a separate
file. The full packaging workflow includes ztoml for reading TOML settings.

The complete [installation guide](../Packaging/README.md) covers dependencies,
native modules, verification, isolated paths and rollback. The packaged release
is currently validated on Mageia Linux x86-64, with startup integration also tested on
AlmaLinux. Other platforms are experimental.

## New in 1.0.0

**psh 1.0.0** is promoted directly from `v1.0.0-rc14` after over a week of daily
soak testing with zero regressions, bugs, or faults — delivering **57.32×**
geometric-mean speedup across all 14 customer workloads (**20.90×–172.67×**;
**50.77×** across all 18 benchmarks) over stock Zsh 5.9.2, strictly
`libc.so.6`-only `bin/psh` (`0.417 ms` / `81` syscalls cold startup), bundled
`pshd` Protocol v5 runtime, opt-in `psh/{json,toml,sqlite,util,prof}` modules,
seven companion projects, and 100% unchanged Oh My Zsh compatibility.
[1.0.0 release notes](../Releases/1.0.0.md)

## New in rc14

Four compiler-grade execution waves (**Waves A, B, C1, and C2**) add fast-path
`emulate -L`/locals/substitutions, typed numeric array shadow views, a
zero-dependency x86-64 hot-loop JIT (`Src/psh_x64.h`, `Src/psh_jit.[ch]`), and
a whole-function x86-64 Super-IR JIT (`Src/psh_fjit.[ch]`, with `PSH_NO_JIT=1`
fallback) — achieving **8.78×** geometric-mean speedup over rc13 across all 14
customer workloads (**2.22×–29.40×**; **8.23×** across all 18 customer + app
benchmarks) and **57.32×** geometric-mean speedup over pristine Zsh 5.9.2
(**20.90×–172.67×**; **50.77×** across all 18 benchmarks), with `chat-layout`
and `coder-layout` up to **29.4×** faster than rc13 (**67.4×–78.5×** vs Zsh),
`fetch-encode` **172.7×** faster than Zsh (**9.73×** vs rc13), and
`zjson-encode-array` **19.25×** faster than rc13 (**64.0×** vs Zsh), while
keeping `bin/psh` strictly **`libc.so.6`-only** with lazy JIT slab allocation
and zero new compatibility departures.
[rc14 release notes](../Releases/1.0.0-rc14.md)

## New in rc13

Bug-fix release on top of `v1.0.0-rc12`: initializes `cli_inf.pending_fd` to `-1`
in `Src/Modules/psh_pshd.c` so the first `pshd_open`, `pshd_close`, `pshd_attach`,
or `zmodload -u psh/pshd` never calls `close(0)` on the shell's stdin, ensures
`PSHD_FD` and `PSHD_LEASE_FD` are allocated on descriptors `>= 3`, and adds
lifecycle FD 0 regression coverage in `Pshd/tests/test_pshd.py`.
[rc13 release notes](../Releases/1.0.0-rc13.md)

## New in rc12

Packaging and test-harness maintenance release on top of `v1.0.0-rc11`: allows
split-symbol `.debug` files (`lib/psh/5.9.2/.debug/{zdraw,zcurl,zmdown}.so.debug`)
in `Packaging/install.py refresh-modules`, guards the Landlock post-check in
`Pshd/tests/test_pshd.py` on kernels without the Landlock LSM (`PSHD_CAPS & 256`),
and detaches suite stdin in `Packaging/test.py` (`stdin=DEVNULL`) so `zdraw`'s
controlling-terminal test passes when run from an interactive PTY.
[rc12 release notes](../Releases/1.0.0-rc12.md)

## New in rc11

Twenty optimization, runtime, and capability rounds (**Rounds 147–166**) across five
waves make `bin/psh` strictly **`libc.so.6`-only** (cutting cold startup to **0.417 ms**
and **81 syscalls** — **1.45×** faster and **55.5%** fewer syscalls than pristine Zsh 5.9.2,
with **−61.4%** smaller non-debug `lib/` via split `.so` debug symbols and precompiled
`.zwc` digests), add unified Clinger/Eisel-Lemire float parsing, Phase E2 mixed
float+array+cond Loop VM, buffered `read`/fast `print`, CoW `pparams`, and parse-cached
nofork `$(...)` — pushing customer workloads up to **1.44×** faster than rc10 and
**17.05×** faster than pristine Zsh 5.9.2 (`endgame` **1.44×** vs rc10 / **10.25×** vs Zsh,
`zcoder` skill-fold **1.24×** vs rc10). On the runtime side, **`pshd` Protocol v5**
(139 KiB, `libc.so.6`-only, 255 KiB idle PSS / 124 KiB Private_Dirty) adds Linux
`clone(CLONE_VM|CLONE_VFORK)` + `pidfd_open`, zero-copy `SCM_RIGHTS` `memfd` (16 MiB),
native WHATWG `--sse`, TCP sockets + zero-fork in-shell HTTP/1.1 server, cross-client
reactive KV + Pub/Sub + crash-proof lease locks, job DAGs & concurrency pools, unprivileged
Linux Landlock + seccomp `--no-net` sandboxing, headless VT100/ANSI PTY screen buffers
(`--vterm`), recursive `inotify` watching (`-R`), and native `openat` + lazy-`dlopen`
PCRE2 search (`pshd_search`) — alongside full RFC 8259 **`psh/json` v2**, native
**`psh/toml`** (**28–84×** faster TOML), **`psh/util` v2**, **`psh/prof` v2** (O(1)
flamegraph/Chrome-trace + `SIGPROF` sampler), and lazy-`dlopen` **`psh/sqlite`** (+ FTS5).
[rc11 release notes](../Releases/1.0.0-rc11.md)

## New in rc10

Ten performance, footprint, and ergonomics rounds (**Rounds 137–146**) add pure-C
IEEE-754 `convfloat()`, ELF `--dynamic-list` export filtering (`−52%` `.dynsym`,
`−9.4%` `.text`, `−78%` `libexec/pshd`), PC-keyed word/assign inline caches,
geometric whole-array appends, composite associative-array keys & `prefork`/`globlist`
bypass, 2-tier pattern caching, `posix_spawn()` for simple external commands & `$(cmd)`,
deferred startup passwd lookup, the Phase E register-unboxed hot-loop super-bytecode VM
(**3.5×–7.0×** faster loops vs rc9; **19×–35×** vs Zsh), `pshd_exec` & ZLE async
helpers (`pshd_zle_attach`/`pshd_zle_detach`), and zero-core-bloat opt-in `psh/util`
and `psh/prof` modules. Customer workloads run up to **1.73×** faster than rc9
(**17.54×** vs pristine Zsh) with lower idle RSS/PSS than both rc9 and stock Zsh.
[rc10 release notes](../Releases/1.0.0-rc10.md) · [Rounds 137–146 summary](../Perf/summary-r137-r146.md)

## New in rc9

Introduces **`pshd`** (`libexec/pshd` + `zmodload psh/pshd`, protocol v4) — a
single-threaded, per-invocation C I/O and process supervision runtime with
`epoll(7)` multiplexing, dynamic high-scale tables, supervised jobs/PTYs,
bidirectional streams, `AF_UNIX` sockets, lazy-`dlopen` `libcurl` async
HTTP/SSE and RFC 6455 WebSockets, monotonic timers, and Linux `inotify`
watchers (~195 KiB idle PSS, linking only `libc`). rc9 also enables full Linux
ELF binary hardening (PIE, Full RELRO, `-fno-plt`, stack canaries,
`_FORTIFY_SOURCE=2`, Intel CET) across `psh`, `pshd`, and all modules, fixes
signal compiler-reordering and queue-overflow bugs, outlines cold signal
delivery (−9.2% `.text`), and restores dedicated per-opcode Math VM threaded
dispatch. [rc9 release notes](../Releases/1.0.0-rc9.md) · [Pshd guide](../Pshd/README.md)

## New in rc8

Fourteen interpreter, startup, memory, and math-VM optimization rounds
(rounds 123–136) deliver **1.22×–4.55×** speedups over rc7 and
**2.09×–10.86×** over pristine Zsh 5.9.2 across all 15 customer workloads,
cut cold startup instructions by **28.6%** (`-24.7%` vs rc7) and static
`.bss` by **53.3%**, cut `$(< 8 MiB)` peak RSS by **47.1%**, make scalar
and array-element `+=` O(N) amortized, and eliminate `fork()` on pure-builtin
command substitutions (`$(emulate)`, `$(pwd)`, `$(echo)`, `$(print)`,
`$(printf)` — **45×–72×** faster). [rc8 release notes](../Releases/1.0.0-rc8.md)

## New in rc7

The native zjson index reduced median indexing time for Podex's Codex
catalog from 93.6 ms to 6.5 ms. Podex reached its composer in 98–104 ms
p95 with its native reader enabled, compared with 114–118 ms for the
Python fallback. rc7 also adds ztoml and updates zdraw, zjson, zcurl and
zmdown. [rc7 release notes](../Releases/1.0.0-rc7.md)

## New in rc6

Reading `${mapfile[$file]}` could terminate psh with SIGBUS if another process
truncated the file during the lookup. rc6 copies the bytes before using them
in a shell value. This fixes a crash seen while pcoder polled a live editor
draft. [rc6 release notes](../Releases/1.0.0-rc6.md)

## New in rc5

Twelve interpreter optimization rounds (rounds 111–122) add fast in-place
subscript tokenization, bounded scalar cursor and length caching, single-pass
`stringsubst()`, fast array reverse-index search and `(j::)` slices, a
float-capable math bytecode VM with math-function dispatch caching, a bounded
compiled-pattern cache, pooled `struct param`/`Heapstack`/pattern-scope
allocations, and per-level scope bucket tracking — plus `psh:` diagnostic
prefixes and updated companion submodules (`zdraw` v0.1.5, `zjson` 0.2.2,
`zmdown` 0.1.1). Across all 15 customer workloads, rc5 runs **1.02×–1.75×**
faster than rc4 and **1.84×–8.42×** faster than pristine Zsh 5.9.2.
See the [rc5 release notes](../Releases/1.0.0-rc5.md) for measurements,
memory tradeoffs and installation details.

## What changes

The accepted changes cover array access and append, metafied strings, ASCII and
multibyte traversal, pattern matching, substitutions, arithmetic conversion,
option emulation and local-parameter cleanup. Eligible paths avoid repeated
work; uncertain cases retain the original implementation.

The package bundles these companion projects:

| Project | Purpose |
| --- | --- |
| **zdraw** | Terminal drawing, Unicode measurement, input and UI companions |
| **zjson** | JSON parsing and encoding with native indexing for eligible large documents |
| **ztoml** | TOML 1.0 parsing and typed queries in Zsh |
| **zcurl** | Native HTTP/HTTPS and WebSocket operations through libcurl |
| **zmdown** | Native Markdown rendering for terminals |
| **zhtml2md** | Pure Zsh HTML-to-Markdown conversion |
| **zoup** | Pure Zsh HTML cleaning |

Pinned sources, provenance, tests and component licences are included. These
projects retain their own APIs and development status.

## Compatibility matters

`$ZSH_VERSION` remains `5.9.2`; stock modules keep their `zsh/*` names. Personal
Zsh startup filenames retain their meaning, while the installer uses separate
psh directories and global configuration. It leaves stable Zsh installed.

Oh My Zsh working unchanged is a release requirement. The validated setup passes
real completion, history, prompt, highlighting, async and Ctrl-C checks without
framework edits. That is coverage of tested configurations, not a guarantee for
every plugin or every Zsh script.

Read [the compatibility policy](../COMPATIBILITY.md) before adopting psh,
especially for native modules. **Universal drop-in compatibility is not claimed.**
Unexpected script failures and memory-safety problems are bugs.

## Feedback and bug reports

Try your real scripts and interactive setup. Report differences from Zsh at the
[issue tracker](https://github.com/ZaguanLabs/psh/issues), with a minimal example,
both versions, relevant options/locale and expected versus actual results.
Please keep credentials and private startup files out of reports.

The [development history](../README.psh.md) retains accepted and rejected trials,
including slower controls. Upstream Zsh's README and `LICENCE`, psh's `LICENSE`,
and bundled third-party notices remain in the source distribution.
