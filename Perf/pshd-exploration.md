# A script-owned pshd for pcoder.psh and Podex

2026-12-06 · Source review, decision criteria and phased experiment plan

The pcoder.psh and Podex launchers each start a dedicated `pshd` at application startup, wait for a readiness handshake, and use that daemon for the invocation. Each invocation owns its own daemon, including two invocations of the same project in the same workspace; `pshd` is **not** a global user-wide singleton, keeping credentials, workspace state, upgrades and blast radius strictly per-invocation. If pcoder.psh's daemon dies, that pcoder.psh invocation restores its terminal and exits while Podex continues. A daemon survives a worker crash and reports the failed request to its app.

This plan deliberately narrows `pshd` to **process execution and supervision** and separates three distinct motivations so no single argument carries the others:

1. **Supervision robustness & deduplication** — retiring duplicated `zpty`/FIFO/tempfile/polling supervision stacks across both apps and closing `SIGKILL`, PID-reuse, orphan-escape and blocked-shell timeout bugs.
2. **Latency reduction** — eliminating launch handshakes, polling jitter, and (if measured to matter) `psh` exec/module-load cost via a single-threaded preloaded zygote.
3. **Platform/protocol services (out of scope)** — MCP/ACP JSON-RPC framing, native HTTP/SSE, and filesystem watching are explicitly excluded from this plan.

There are no timings yet. **Phase 0 is trace-only with pre-registered kill criteria**, followed by a **Phase 1 time-boxed spike** that includes an **in-process native supervision module** control to test what a separate daemon process uniquely buys.

## Platform, dependency and repository decisions

- **Require `psh` and delete the old supervision stacks.** Both apps already rely on `psh`-only components (`zdraw`, `zjson`, `psh -f` workers). Keeping a stock-Zsh or `--no-daemon` fallback would mean maintaining two supervision stacks forever. Instead, degradation lives **inside `pshd`**: if `pidfd`/`clone3`, `PR_SET_CHILD_SUBREAPER`, or cgroup v2 delegation are unavailable (older kernels or restrictive container seccomp profiles), `pshd` falls back internally to `SIGCHLD` + `waitpid` + process groups. If even baseline startup fails, fail fast with a clear error. Delegated sub-invocations attach via a scoped child socket rather than falling back to `zpty`.
- **Linux-first, POSIX-clean core, macOS later.** All release and chaos gates—including the double-fork + `setsid()` orphan-escape gate—are defined and enforced on Linux (and WSL) first. The core coordinator uses portable POSIX primitives (`poll(2)`, `socketpair`, `SIGCHLD` self-pipe + `waitpid(-1, WNOHANG)`, `setsid()`/PGIDs, `mkstemp` + immediate `unlink()`) with small OS-specific hardening hooks so macOS can follow later with an explicitly documented weaker (PGID-scoped) orphan guarantee.
- **Integral part of the `psh` repository (two clean halves).**
  - **`Pshd/` (standalone C daemon, zero `psh` dependency):** speaks a small v1 protocol over an inherited `socketpair` and runs its own fast unit, fuzz and chaos suites (`make -C Pshd test`) without rebuilding `psh` core. Packaged into `libexec/pshd` and discovered via `psh-config --pshd`.
  - **`Src/Modules/psh_pshd.{c,mdd}` (tiny `psh`-coupled client module `psh/pshd`):** resolves host symbols against the `psh` SDK, acknowledges scope indexing (`psh_scope_module_ack`), and is gated by `Packaging/verify.py` (native-loader + Oh My Zsh gates). Keep its ABI surface minimal: `socketpair` + spawn + handshake (`psh-config --build-id` + protocol version), non-blocking framed I/O, and unified `poll()` over `[terminal_fd, pshd_fd, monotonic_deadline]`.
- **No speculative wire-protocol generality.** Because client and daemon are strictly paired by `psh-config --build-id`, there is zero cross-version wire-compatibility burden. Design the smallest v1 protocol for the two real consumers and evolve it freely.

### Explicit non-goals

- **No native HTTP/SSE transport inside `pshd`.** Pure C without a TLS dependency cannot do HTTPS, and placing HTTP credentials in `pshd` contradicts its scrubbed-environment boundary. HTTP tools remain ordinary supervised child processes.
- **No MCP/ACP JSON-RPC framing proxy inside `pshd`.** Putting a C parser for a churning spec in the path of all tool traffic to save ~1 tiny wrapper process per server is a poor risk/reward tradeoff.
- **No filesystem watching (`inotify`/`kqueue`) in this plan.** Valuable later, but a separate feature with its own OS split; it can reuse the event loop once execution/supervision proves itself.
- **No multithreaded coordinator.** Single-threaded `poll(2)` handles one invocation's dozens of FDs with negligible CPU while eliminating the `PR_SET_PDEATHSIG` thread-exit trap and multithreaded-`fork()` hazards.

## What the projects launch today

| Path | What runs today | What supervision / zygote could change |
| --- | --- | --- |
| **Podex transcript preview** | Debounces selection changes by 80 ms via `$EPOCHREALTIME`. With `psh/json`, opens a coprocess running `psh -f lib/thread_preview.psh`, which loads `system`/`stat`/`zjson`, sources thread helpers, reads ≤ 1 MiB from the journal tail, and emits up to six captions as JSON. Cancels superseded children, polls an FD, publishes after EOF and `wait`. Has a Python fallback (`session_store.py`). | Retires ad-hoc cancel/poll plumbing via native latest-wins (`supersede`) slots + monotonic debounce, and tests whether zygote pre-warming cuts visible latency beyond the 80 ms debounce. Measure from both selection change and debounce expiry. |
| **pcoder.psh search** | `tool_search` launches `psh -df scripts/search.zsh`. In the TUI it goes through a `zpty` controller with a private PGID, `.pid`/`.ready`/`.status`/`.done` tempfile handshake, 10–20 ms `zselect` polling, and output/status files. The worker sets `ulimit -f 16`, runs `rg` as a coprocess, bounds output, loads `zjson` and formats the result. Non-TUI launches directly. | Separates removing the `zpty`/tempfile/polling launch handshake from pre-warming the worker via zygote `fork()`. Small tracked trees, no-match searches and short results test startup; broad searches show where `rg` dominates. |
| **pcoder.psh commands, background tasks & delegates; Podex shell/process jobs** | Both apps independently maintain `zpty` session leaders looping forever (`while true; do zselect -t 60000; done`) to pin PGIDs against PID reuse, per-job `mkfifo` (Podex) or status tempfiles (pcoder), manual `SIGTERM` → grace → `SIGKILL` escalation, and bounded head/tail output capture. | Primary **dedup & robustness** target: replaces both fragile shell supervision stacks with one supervisor (native `poll`, bounded capture with unlinked spill, monotonic deadlines, PTY resize, subreaper/PGID cleanup). |
| **Podex file mentions** | Uses `rg` directly when installed, else `psh -f lib/file_scan.psh`. Retains bounded path list for ranking. | Low priority unless traces show repeated fallback launches. |
| **Podex reader, diff, selected skills, worktrees** | Uses `codex sandbox` (and separate sessions for worktrees) with credential stripping and process-group ownership. | Route through supervised fresh jobs carrying exact `sandbox_argv`, scrubbed env, and PGID contract. |
| **Podex sandboxed patch (`sandbox_patch`)** | `codex sandbox` wraps `patch_worker.psh`, holding reviewed source/directory descriptors open in one worker across user approval. | **Migrate LAST** (highest TOCTOU risk, zero startup payoff), gated by a `/proc/<pid>/{environ,fd,status,ns}` launch-equivalence diff harness. |
| **MCP, Codex app-server, ACP, HTTP & relay workers** | Already long-lived coprocesses or background workers with bidirectional streaming. | Keep protocol framing and credentials in existing workers; optionally supervise their process lifetimes as ordinary jobs later without moving protocol parsing into `pshd`. |

Source entry points: [Podex thread picker](../../../../ai/zaguan/labs/podex/lib/thread_picker.psh), [preview worker](../../../../ai/zaguan/labs/podex/lib/thread_preview.psh), [file mentions](../../../../ai/zaguan/labs/podex/lib/file_mentions.psh), [sandbox selection](../../../../ai/zaguan/labs/podex/lib/permissions.psh), [Podex process supervisor](../../../../ai/zaguan/labs/podex/lib/processes.psh), [Podex screen loop](../../../../ai/zaguan/labs/podex/lib/screen.psh#L823-L846), [pcoder tool dispatch](../../../../ai/zaguan/labs/pcoder.psh/lib/tools.zsh), [process controller](../../../../ai/zaguan/labs/pcoder.psh/lib/process.zsh), [background tasks](../../../../ai/zaguan/labs/pcoder.psh/lib/tasks.zsh), [delegates](../../../../ai/zaguan/labs/pcoder.psh/lib/delegate.zsh), [terminal poll](../../../../ai/zaguan/labs/pcoder.psh/lib/terminal.zsh#L111-L120), and [search worker](../../../../ai/zaguan/labs/pcoder.psh/lib/search.zsh).

Existing rc7 measurements report that Podex catalog indexing fell from 93.6 ms to 6.5 ms on a 668 KB input after native indexing ([Podex rc7 evidence](podex-json-index.md)); the pcoder rc3 report profiles input, repaint and stream processing ([pcoder rc3 profile](../../../../ai/zaguan/labs/pcoder.psh/docs/psh-rc3-profile.md)). Neither measures launch counts, handshake overhead, or `pshd` memory/latency.

## Comparison arms (controls)

| Arm | What it tests | What it can and cannot do |
| --- | --- | --- |
| **1. Current baseline** | Unmodified apps on preceding accepted `psh` release (plus pristine Zsh where supported). | Reference for output, status, latency, wakeups and memory. |
| **2. In-process native supervision module (no daemon)** | Small `psh` module using `poll()`, `setpgid`, `pidfd`/waitpid, and unified terminal+job waiting with **zero daemon process**. | Eliminates `zpty`/FIFO/tempfile handshakes, `zselect` 10 ms ticks, `FD_SETSIZE`, and IPC framing. **Cannot** clean up jobs if the foreground app is `SIGKILL`ed, enforce timeouts/draining while the single-threaded shell is blocked in `zdraw`/Zsh, or act as a clean preloaded zygote (forking the live TUI shell clones ncurses/`zdraw`, open pipes, secrets and dirty heap). |
| **3. Single-threaded `pshd` + optional single-threaded `psh` zygote** | Proposed architecture. Single-threaded `poll(2)` coordinator supervising fresh jobs and (if justified) a clean preloaded single-threaded `psh` zygote that `fork()`s disposable interpreters with CoW page sharing. | Passes `SIGKILL` cleanup, blocked-shell timeout enforcement, and clean zygote isolation—at the cost of a small extra process, IPC framing, and C security surface. Zero hidden-state leakage or heap ratcheting across requests because every zygote child exits after one request. |
| **4. Reusable warm `psh` worker loop (demoted / contingency only)** | Reuses one `psh` interpreter across multiple requests without `fork()`. | **Not built in Phase 1.** Reusing a live Zsh process carries a large state-hygiene burden (`REPLY`, `MATCH`, `ERRNO`, `$PATH` hash table, `umask`, `rlimit`, `LC_ALL`, native `ZJSON_*`/`psh_json` scratch, scope-index opt-out, leaked FDs, and no interactive `malloc_trim()` reclamation—see [COMPATIBILITY.md](../COMPATIBILITY.md#L531-L546)). Only reconsider if Phase 1 proves zygote `fork()` cost itself eats a meaningful share of the latency budget. |

A thread per `psh` interpreter remains out of scope: the tree exports mutable parameter/option/job/signal/terminal state, native modules resolve host symbols at runtime, and threads share kernel `cwd`, FD table, signal dispositions, `umask` and PID. [Parameters](../Src/params.c#L487), [options](../Src/options.c#L46), [jobs](../Src/jobs.c#L73), [signals](../Src/signals.c#L39), [terminal state](../Src/init.c#L62), [module loader](../Src/module.c#L1903), [Linux pthreads](https://man7.org/linux/man-pages/man7/pthreads.7.html), [Linux fork semantics](https://man7.org/linux/man-pages/man2/fork.2.html)

## Pre-registered decision & kill criteria (commit before Phase 0)

Every threshold below is committed **before** Phase 0 traces are collected. Tuning them afterward must be recorded explicitly as a policy change rather than a post-hoc rationalization.

### 1. External daemon vs. in-process native module
Two pass/fail correctness gates come **before** milliseconds:
1. **App-`SIGKILL` cleanup:** Active jobs and their descendants are terminated promptly after the foreground app is killed with `SIGKILL`.
2. **Blocked-shell enforcement:** Timeouts, `SIGTERM` → grace → `SIGKILL` escalation, and output draining remain enforced while the single-threaded foreground shell is blocked (e.g., in `zdraw` or synchronous Zsh).

Only if an in-process native module can pass both gates does the choice become a latency/complexity comparison—and if it passes both with close numbers, **ship the in-process module instead of `pshd`**.

### 2. Supervision dedup & robustness gate (independent of latency)
Even if warm/zygote execution saves zero milliseconds, supervision replacement proceeds only if it meets concrete deletion and test criteria:
- **Code deleted:** Retire both apps' `zpty` keepalive leaders, per-job `mkfifo` helpers, `.pid`/`.ready`/`.status`/`.done` tempfile handshakes, and 10–25 ms polling loops (track exact deleted line count across `Podex` and `pcoder.psh` with zero fallback stack left behind).
- **Failure modes closed by automated tests:** PID/PGID reuse safety, Linux orphan-escape containment (double-fork + `setsid()`), terminal restoration on fatal daemon loss, and 500 MiB backpressure without deadlock or input starvation.

### 3. User-visible latency gate (independent gate for zygote / warm work)
- Add a preloaded zygote only if Phase 0–1 shows **≥ 15–20 ms reducible p95 latency** on target operations:
  - For Podex preview, measure from **both selection change and debounce expiry** (since the 80 ms debounce dominates perceived time).
  - For pcoder.psh search, measure both small/no-match and broad searches across TUI and non-TUI paths.
- Only investigate a reusable warm loop if Phase 1 measures zygote `fork()` overhead itself consuming a material share of that budget.

### 4. Startup, wakeup, and per-component memory budgets
- **Launcher startup penalty:** Daemon spawn + readiness handshake **≤ 5–10 ms p95** so short invocations do not regress.
- **Idle TUI wakeups:** **Near zero** (replacing 40–100 Hz polling loops when no job/timer is active).
- **Per-component memory** (Linux `smaps_rollup` PSS, never summed per-process peak RSS; virtual size and allocator reservations reported separately):
  - `pshd` coordinator alone: **~1–2 MiB target, ≤ 5 MiB hard ceiling** net PSS.
  - Preloaded `psh` zygote (if adopted): tracked separately by **unshared PSS**, with **zero idle workers by default** (lazy start + idle retirement).

## Technical, security and portability requirements (Ring 1, not later polish)

### Security & isolation (mandatory in v1)
- **Fuzzing & strict bounds on C parsers.** Job specs, argv, env deltas and output originate from model/tool traffic through the app. Enforce strict frame/field length caps and ship a fuzzing harness for both the wire framer and job-spec parser from v1.
- **Process hardening & same-UID threat model.** Set `PR_SET_DUMPABLE=0` on Linux (`ptrace(PT_DENY_ATTACH)` + `RLIMIT_CORE=0` on macOS) so same-UID children cannot inspect `pshd`'s `/proc/<pid>/environ` or memory. Document explicitly what an unsandboxed vs. sandboxed same-UID child can still do (signals, ptrace scope).
- **Scrubbed daemon environment.** Start `pshd` with credentials stripped (`CODEX_API_KEY`, `CODEX_ACCESS_TOKEN`, etc. never enter `pshd`'s environment); pass per-job environment deltas explicitly, deny-by-default for secrets.
- **Zero-leak disk spill.** Bounded capture that spills to disk creates files `0600` inside private `XDG_RUNTIME_DIR` using `mkstemp()` + immediate `unlink()` so the kernel reclaims blocks even on `SIGKILL`—no orphaned files containing tool-output secrets.
- **Trust domains are one-way ratchets.** Never reuse any pre-warmed worker across sandbox or workspace trust boundaries; keep zygote templates strictly limited to trusted, unsandboxed app helpers.

### Event loop, flow control & truncation
- **Client transport (`zsocket`/`zselect` limits).** Stock [zsh/net/socket](../Src/Modules/socket.c) lacks `socketpair(2)`, `shutdown(SHUT_WR)` and `SCM_RIGHTS`; [zsh/zselect](../Src/Modules/zselect.c#L52-L76) is capped at `FD_SETSIZE` (1024) with 10 ms ticks. The thin native client module handles anonymous `socketpair`, binary framing, `MSG_NOSIGNAL` (Linux) / `SO_NOSIGPIPE` (macOS) so dead-daemon writes never fire `SIGPIPE` before terminal restoration, and `fcntl(FD_CLOEXEC / O_NONBLOCK)` (safe in a single-threaded coordinator).
- **Unified TUI wait.** [pcoder.psh](../../../../ai/zaguan/labs/pcoder.psh/lib/terminal.zsh#L113-L116) already extracts `TERMINAL_INPUT_FD` from `zdraw`, while [Podex](../../../../ai/zaguan/labs/podex/lib/screen.psh#L823-L846) blocks inside `zdraw timeout stdscr` (blind to daemon EOF until timeout/key). Both apps move to one `poll()` over `[terminal_input_fd, pshd_fd, monotonic_deadline]`.
- **Per-stream credit/window flow control.** One multiplexed control socket serving concurrent jobs requires per-stream byte credits/windowing so a noisy child cannot head-of-line-block cancellations, previews, or control replies.
- **UTF-8- and ANSI-escape-safe truncation.** Keep raw byte capture caps and spill in `pshd`, and ensure head/tail boundary cuts never split a UTF-8 codepoint or CSI/OSC escape sequence (either explicitly boundary-aware or applied in the app's existing character-level truncator).
- **Monotonic clocks everywhere.** Use `CLOCK_MONOTONIC` (not `$EPOCHREALTIME`) for all deadlines, debounces, grace periods, and latency metrics.

### Process, subreaper & PTY semantics
- **PGID isolation for `pshd` itself.** Call `setpgid(0, 0)` at daemon startup so interactive terminal Ctrl-C (`SIGINT`) cannot kill `pshd`.
- **Subreaper + zombie reaping + detached-job policy.** On Linux, `prctl(PR_SET_CHILD_SUBREAPER, 1)` adopts escaped double-forked grandchildren—which changes semantics for commands that intentionally daemonize (e.g., `nohup` dev servers). Define an explicit **detached-job flag/policy** (default: kill all descendants on cancel/exit). Because adopted grandchildren have no tracked `pidfd`, `pshd` **must** run a generic `SIGCHLD` self-pipe + `waitpid(-1, WNOHANG)` drain loop to reap all adopted zombies.
- **Cgroup v2 & fallback.** Probe unprivileged cgroup v2 delegation dynamically; never assume it works under SSH, `tmux`, or containers. Fall back cleanly to subreaper + `setsid()`/PGID (Linux) or `SIGCHLD` + `waitpid` + `setsid()`/PGID (restricted seccomp / future macOS).
- **PTY details.** Set controlling terminal and clean termios defaults, forward outer `SIGWINCH` → `TIOCSWINSZ`, handle carriage-return progress lines cleanly, and handle both Linux `EIO` and macOS `EOF` (0 bytes) on last-slave-close without losing buffered trailing bytes.
- **macOS zygote caveat (for later macOS port).** On macOS, `fork()` without `exec()` aborts if Objective-C, CoreFoundation, or `libdispatch` was initialized beforehand. Any zygote template on macOS must audit `otool -L` to ensure only pure C/POSIX modules (`system`, `stat`, `psh/json`) are loaded prior to `fork()`.
- **Built-in flight recorder (`stats`).** Include a lightweight introspection request returning active jobs, PIDs/PGIDs, zygote state, `smaps_rollup` PSS, queue depth, and recent monotonic request traces for debugging without attaching `strace` to a TUI.

## Ownership and failure

- **Startup and transport.** The launcher starts `pshd` from the exact pinned release path (never an unpinned `$PATH` lookup), validates `psh-config --build-id` and protocol version over the private inherited `socketpair`, and polls the single client FD in its event loop.
- **Daemon failure.** Startup failure, daemon exit, or control-channel EOF is fatal to the owning invocation. Stop submissions, fail pending requests, restore terminal state (raw mode, alt-screen, mouse/bracketed paste) cleanly without `SIGPIPE` abort, run app cleanup, and exit non-zero. For mutating jobs, a lost completion means an uncertain outcome—preserve that distinction and never silently replay.
- **Worker failure.** An isolated worker crash fails its request; `pshd` reaps its descendants/descriptors and reports failure while the app continues other work. Replayable-read retry policy stays in the operation contract.
- **Cleanup in both directions.** On normal exit, the app closes submissions, `pshd` cancels/drains owned work per contract, and the launcher reaps `pshd`. On app crash/EOF, `pshd` tears down all non-detached jobs and exits. Set `FD_CLOEXEC` everywhere and close inherited channel copies in descendants.

## Phased execution plan

1. **Phase 0 — Trace only (zero new code).**
   - Commit the pre-registered thresholds above before taking measurements.
   - Trace representative `Podex` (short picker visit, rapid navigation on realistic journals, long idle, workspace switch) and `pcoder.psh` (repeated small/no-match and broad local searches, TUI and non-TUI) sessions to decompose the **four stacked costs**:
     1. `zpty` / `mkfifo` / tempfile handshake + 10–25 ms polling latency,
     2. `fork` + `exec` of `psh` + module/autoload/`source` setup,
     3. child `exec` (`rg`, `python3` fallbacks), and
     4. actual payload work.
   - Record launch counts, concurrency, cancellations, idle wakeups/sec, and `smaps_rollup` PSS separately from latency runs.
2. **Phase 1 — Time-boxed throwaway spike.**
   - Build the smallest prototype needed to benchmark three arms on the same fixtures: **(a) current baseline**, **(b) in-process native supervision module**, and **(c) single-threaded `pshd` + single-threaded `psh` zygote**. Skip the warm reusable loop and threaded arms.
   - Evaluate against the two pass/fail correctness gates (`SIGKILL` cleanup, blocked-shell timeouts) and the latency/startup/PSS thresholds. Stop or ship the in-process module if `pshd` fails to clear its gates.
3. **Phase 2 — Production supervision & client module (if Phase 1 justifies `pshd`).**
   - Create the `Vendor/`-pinned repo with standalone `pshd` (v1 minimal protocol, fuzzing harness, `PR_SET_DUMPABLE=0`, scrubbed env, `mkstemp`+`unlink` spill, credit flow control, `SIGCHLD`+subreaper reaping, `stats` endpoint) and the tiny `psh` client module (`socketpair`, framing, `SCM_RIGHTS`, unified `poll()`).
   - Migrate Podex preview, pcoder.psh search, and general command/task/PTY supervision; **delete the old `zpty`/FIFO/tempfile stacks** across both apps.
   - Pass all chaos, backpressure, orphan-escape, FD-leak and memory-soak gates:
     - **Dual-app `SIGKILL` check:** Run Podex and pcoder.psh together; `SIGKILL` each daemon during active raw-mode UI. Verify prompt exit, full terminal restoration, job cleanup, and zero impact on the other app.
     - **Orphan-escape check (Linux):** Cancel a job that double-forks and calls `setsid()`; verify zero surviving descendants.
     - **Backpressure check:** Stream 500 MiB continuous stdout/stderr from one job while typing in the TUI and issuing another request; verify zero deadlock, responsive input, bounded memory, and no head-of-line starvation.
     - **FD-leak & memory-soak check:** Run 1,000 previews + 200 searches; verify `/proc/<pid>/fd` counts return to baseline and `smaps_rollup` private-dirty memory stays within budget.
4. **Phase 3 — Zygote optimization (only if Phase 0–1 cleared the ≥ 15–20 ms latency gate).**
   - Add the single-threaded preloaded `psh` zygote with lazy startup, zero idle workers by default, and `.zwc`/source staleness policy. Only evaluate a reusable warm loop if measurements prove zygote `fork()` cost itself is material.
5. **Phase 4 — High-risk tail & macOS follow-up.**
   - Migrate `sandbox_patch` **last**, gated by a launch-equivalence harness diffing `/proc/<pid>/{environ,fd,status,ns}` between old and new launch paths.
   - Audit remaining launch sites and non-interactive subcommands (completion/help) before requiring a daemon handshake there.
   - Add macOS backend/gates later (`kqueue`/PGID, `SO_NOSIGPIPE`, `PT_DENY_ATTACH`, `EOF` PTY drain, `otool -L` zygote check, `proc_pid_rusage` stats) with its explicitly weaker orphan guarantee documented.

Any `psh` release candidate touching the client module or packaging requires the differential and upstream suites and `Packaging/verify.py verify` before activation, including the native-loader check against the matching SDK and the unchanged Oh My Zsh terminal gate (active highlighter, ZLE, completion, history, prompt and async behavior). [Development contract](../AGENTS.md)

Reviewed psh at `fd744a5`, pcoder.psh at `0d7c656`, and Podex at `4042748`. Both app worktrees already had local changes. The installed binary identified itself as `psh 1.0.0-rc7 (zsh 5.9.2)`; this review used it only to check the version.
