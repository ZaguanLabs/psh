# psh — Performance SHell

**psh 1.0.0**, based on Zsh 5.9.2, is a performance fork of Zsh.
Performance takes priority, with broad Zsh compatibility and documented breaking
changes allowed where their benefits justify them. **Oh My Zsh must work
unchanged.** Universal drop-in compatibility is not promised; undocumented or
accidental language/evaluation differences remain bugs. See the
[compatibility policy and intentional differences](COMPATIBILITY.md).

Changes are measured against a pristine build and checked for expansion,
quoting, options, emulation, captures, native APIs and signal behavior.
Measurements include gains and regressions.

The author's Zsh projects are the primary customer workloads. Their profiles
guide optimization priorities; project kernels and controls accompany focused
shell benchmarks.

**1.0.0** is the first stable release, promoted directly from `v1.0.0-rc14`
after over a week of daily soak testing with zero regressions, bugs, or faults —
combining the Waves A–C2 x86-64 hot-loop and whole-function JITs (**57.32×**
geomean speedup across all 14 customer workloads and **50.77×** across all 18
benchmarks over stock Zsh 5.9.2), strictly `libc.so.6`-only `bin/psh`
(**0.417 ms** / **81 syscalls** cold startup), full ELF hardening, bundled
`pshd` Protocol v5 runtime, opt-in native `psh/*` modules, seven companion
projects, and 100% unchanged Oh My Zsh compatibility.
[1.0.0 release notes](Releases/1.0.0.md)

rc14 delivers four compiler-grade execution waves (**Waves A, B, C1, and C2**):
fast-path `emulate -L`/locals/substitutions, typed numeric array shadow views, a
zero-dependency x86-64 hot-loop JIT, and a whole-function x86-64 Super-IR JIT
(with `PSH_NO_JIT=1` fallback) — delivering **8.78×** geometric-mean speedup over
rc13 across all 14 customer workloads (**2.22×–29.40×**; **8.23×** across all 18
customer + app benchmarks) and **57.32×** over stock Zsh 5.9.2 (**20.90×–172.67×**;
**50.77×** across all 18 benchmarks), while keeping `bin/psh` strictly
`libc.so.6`-only with lazy JIT slab allocation and 100% unchanged Oh My Zsh
compatibility. [rc14 release notes](Releases/1.0.0-rc14.md)

rc13 fixes a critical regression introduced after rc10 in `psh/pshd`
(`Src/Modules/psh_pshd.c`), where `cli_inf.pending_fd` was left zero-initialized
in `.bss` (`0` instead of `-1`), causing the first `pshd_open`, `pshd_close`,
`pshd_attach`, or `zmodload -u psh/pshd` to execute `close(0)` and destroy the
shell's stdin. It also guards `PSHD_FD` and `PSHD_LEASE_FD` allocation against
low descriptors (`< 3`) and adds regression coverage in `Pshd/tests/test_pshd.py`.
[rc13 release notes](Releases/1.0.0-rc13.md)

rc12 fixes three packaging and test-harness issues found during multi-host rollout
of rc11: split `.debug` module allowlisting in `Packaging/install.py refresh-modules`,
Landlock-capability gating in `Pshd/tests/test_pshd.py` on kernels without Landlock,
and `stdin=DEVNULL` isolation in `Packaging/test.py` for interactive PTY runs.
[rc12 release notes](Releases/1.0.0-rc12.md)

rc11 delivers twenty optimization, footprint, and runtime rounds (**Rounds 147–166**):
strictly `libc.so.6`-only `bin/psh` (**0.417 ms** / **81 syscalls** cold startup — **1.45×**
faster than Zsh, **−61.4%** runtime `lib/` via split `.so` debug symbols), Clinger/Eisel-Lemire
float parsing, Phase E2 mixed float+array+cond Loop VM, buffered `read`/fast `print`, CoW
`pparams`, O(N²) pattern/flusher fixes, **`pshd` Protocol v5** (`vfork`/`pidfd`/`memfd`,
native SSE, TCP + in-shell HTTP/1.1 server, cross-client KV/Pub-Sub/lease locks, job DAGs &
pools, Landlock + seccomp `--no-net` sandboxing, headless VT100 PTY screen buffer, recursive
`inotify` `-R`, native `pshd_search` with lazy PCRE2), plus **`psh/json` v2**, native
**`psh/toml`**, **`psh/util` v2**, **`psh/prof` v2** (flamegraph/Chrome-trace/`SIGPROF`),
and lazy-`dlopen` **`psh/sqlite`** (+ FTS5) — running up to **1.44×** faster than rc10 and
**17.05×** faster than pristine Zsh 5.9.2 with lower idle PSS/Private_Dirty than stock Zsh.
[rc11 release notes](Releases/1.0.0-rc11.md)

rc10 delivers ten optimization, footprint, and ergonomics rounds (**Rounds 137–146**):
pure-C IEEE-754 `convfloat()`, ELF `--dynamic-list` & `.eh_frame` slimming (`−8.5%`
`bin/psh`, `−52%` `.dynsym`, `−78%` `libexec/pshd`, leaner idle PSS than stock Zsh),
PC-keyed word/assign inline caches, geometric array appends, composite hash keys &
`prefork`/`globlist` bypass, 2-tier pattern caching, `posix_spawn()` simple/`$(cmd)`
fast paths, deferred startup `getpwuid()` & 64 KiB history buffering, the Phase E
hot-loop super-bytecode VM (**3.5×–7.0×** vs rc9, **19×–35×** vs Zsh), `pshd_exec`
& ZLE async helpers, and zero-bloat opt-in `psh/util` and `psh/prof` modules — running
up to **1.73×** faster than rc9 (**17.54×** vs pristine Zsh 5.9.2) across customer
workloads. [rc10 release notes](Releases/1.0.0-rc10.md) · [Rounds 137–146 summary](Perf/summary-r137-r146.md)

rc9 bundles **`pshd`** (`libexec/pshd` + `zmodload psh/pshd`, protocol v4) for
unified per-invocation job/PTY supervision, bidirectional streams, `AF_UNIX`
sockets, lazy-`dlopen` async HTTP/SSE & WebSockets, monotonic timers, and
`inotify` watches (~195 KiB idle PSS), enables full Linux ELF hardening (PIE,
Full RELRO, `-fno-plt`, stack canaries, `_FORTIFY_SOURCE=2`, Intel CET), fixes
signal barrier and queue-overflow bugs, outlines cold signal delivery
(−9.2% `.text`), and optimizes Math VM machine code.
[rc9 release notes](Releases/1.0.0-rc9.md) · [Pshd guide](Pshd/README.md)

rc8 delivers fourteen optimization rounds (rounds 123–136) across startup,
pipeline execution, command/local/function dispatch, the math VM, geometric
`+=` growth, no-fork pure-builtin `$()`, and single-pass double-quoted
interpolation — running **1.22×–4.55×** faster than rc7 and **2.09×–10.86×**
faster than pristine Zsh 5.9.2 while cutting static `.bss` by **53.3%** and
cold startup instructions by **28.6%**. [rc8 release notes](Releases/1.0.0-rc8.md)

rc7 adds a native zjson index for large documents and bundles ztoml for
typed TOML queries. [rc7 release notes](Releases/1.0.0-rc7.md)

rc6 fixes a shell crash when another process truncates a file
during a `mapfile` lookup. [rc6 release notes](Releases/1.0.0-rc6.md)

[rc5](Releases/1.0.0-rc5.md) delivers rounds 111–122 (in-place subscript
tokenization, scalar cursor/length caching, single-pass `stringsubst`, fast
array reverse-index & `(j::)` slices, float-capable math bytecode VM, math
function dispatch cache, compiled-pattern cache, bounded param/Heapstack pools,
and per-level scope tracking), `psh:` diagnostic prefixes, and updated
ZaguanLabs submodules (`zdraw` v0.1.5, `zjson` 0.2.2, `zmdown` 0.1.1) — running
1.02×–1.75× faster than rc4 and 1.84×–8.42× faster than pristine Zsh 5.9.2.

```sh
git clone --recurse-submodules git@github.com:ZaguanLabs/psh.git
cd psh
python3 Perf/build.py
./psh --version
# psh 1.0.0 (zsh 5.9.2)
./psh -dfc 'print -r -- "$ZSH_VERSION"'
# 5.9.2
```

The build uses Python 3.12+, a C compiler and Make. A clone also needs Git
and the upstream tag. The attached source release contains a verified baseline
archive and builds without Git history. It restores the original
release sources from that tag or bundled archive and verifies all 1,847 file
hashes before building the baseline. The supplied release's generated configure
script and documentation are included. Builds and private native modules live
under `.work/`; `./psh` is the local executable. This development build does not
install a system shell.

For daily use, the separate [installation workflow](Packaging/README.md) builds
an isolated `/usr/local/psh` distribution, bundles zdraw, zjson, ztoml, zcurl,
zmdown, zhtml2md, and zoup, and registers `/usr/local/bin/psh` in `/etc/shells` after
validation. The stable Zsh installation remains in place.

For a shallow clone, fetch the baseline tag first:

```sh
git fetch origin tag upstream/zsh-5.9.2
```

- [Latest integration: zdraw 0.1.4 and curses readback safety](Perf/round47.md)
- [Current private rc0 optimization, measurements and installed build](Perf/round28.md)
- [Release profile and binary-size details](Releases/rc0-release-profile.md)
- [Oh My Zsh compatibility gate and fresh release-build profiles](Perf/round21.md)
- [Original RC notes, binary-size explanation and validation](Releases/1.0.0-rc0.md)
- [Compatibility policy and reporting regressions](COMPATIBILITY.md)
- [Project details and accepted optimizations](README.psh.md)
- [Build, comparison and benchmark workflow](Perf/README.md)
- [Customer project workloads and remaining coverage](Perf/customer-projects.md)
- [Source-review coverage](Perf/audit.md)
- [Deeper review: arithmetic, locale costs, arrays and allocation](Perf/round19.md)
- [Daily installation and bundled packages](Packaging/README.md)
- [Upstream bug report, backported fix and reproducer](Perf/upstream-terminator-read.md)

The review is ongoing. Test results are evidence of compatibility, not proof of
complete equivalence. `$ZSH_VERSION` remains 5.9.2 and modules retain their Zsh names.
Project version reporting and private integration paths are documented exceptions.

The original [Zsh README](README), [Zsh licence](LICENCE), and per-file notices
are retained. The repository's existing [ZaguanLabs license](LICENSE) is also
preserved.
