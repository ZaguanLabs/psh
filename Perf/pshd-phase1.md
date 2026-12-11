# pshd Phase 1: Throwaway spike — in-process module vs. external single-threaded `pshd`

2026-12-06 · Throwaway prototypes in `.work/pshd-phase1/` · Zero changes to `psh`, `Podex`, or `pcoder.psh`

## What was built

Following the Phase 0 finding that cold `psh` startup is only 1.1–3.5 ms (killing the zygote and warm-worker pool under Gate C), Phase 1 built two minimal C prototypes compiled against `psh 1.0.0-rc7` (`15ddcdedf365`, `$(psh-config --headers-root)`) with `psh_scope_module_ack(m)`:

- **Arm 2 — In-process native supervision module (`spike_inproc.c` → `spike_inproc.so`):** `fork()` + `setsid()` + `PR_SET_PDEATHSIG(SIGKILL)` + `poll(2)` over `[pipe_fd, term_fd]` with `CLOCK_MONOTONIC` deadlines. No daemon process.
- **Arm 3 — Minimal single-threaded C `pshd` (`spike_pshd.c`, zero `psh` dependency) + tiny `psh` client module (`spike_client.c` → `spike_client.so`):**
  - `setpgid(0, 0)`, `sigprocmask(SIG_SETMASK, empty)` (clearing inherited blocked `SIGCHLD`), `PR_SET_DUMPABLE=0`, `PR_SET_CHILD_SUBREAPER=1`, scrubbed credential env (`CODEX_API_KEY`, `CODEX_ACCESS_TOKEN`, `OPENAI_API_KEY`).
  - Single-threaded `poll(2)` loop with `SIGCHLD` self-pipe + generic `waitpid(-1, WNOHANG)` reaping, `CLOCK_MONOTONIC` deadlines (`SIGTERM` → 200 ms grace → `SIGKILL` + subreaper orphan sweep), bounded head+tail capture with `mkstemp(0600)` + immediate `unlink()` spill, latest-wins `slot` superseding, `HELLO`/`READY` build-id + protocol handshake, and `STATS` introspection.
  - Client module handles `socketpair(AF_UNIX, SOCK_STREAM)`, spawn + handshake, `MSG_NOSIGNAL` binary framing, and unified `poll([pshd_fd, term_fd])`.

## 1. Gate A: Pass/fail correctness & chaos comparison

| Test | Arm 2 (in-process module) | Arm 3 (external `pshd`) |
| --- | --- | --- |
| **A1a. App `SIGKILL` (child + grandchild in PGID)** | **FAIL** — `PDEATHSIG` killed only the direct child; grandchild `sleep 30` survived. | **PASS** — 0 survivors (daemon saw socket EOF, killed PGID). |
| **A1b. App `SIGKILL` (double-fork + `setsid()` orphan)** | **FAIL** — escaped orphan survived. | **PASS** — 0 survivors (subreaper adopted & killed orphan). |
| **A2. Blocked-shell timeout (`SIGTERM`→200 ms→`SIGKILL` while shell blocked 1.2 s)** | **FAIL** — child remained alive at 750 ms until shell unblocked. | **PASS** — child killed at ~500 ms while shell stayed blocked (`exit=124 to=1`). |
| **A3. 128 MiB continuous stdout while shell blocked 500 ms** | **FAIL** — child stalled on full pipe buffer until shell unblocked. | **PASS** — drained all 128 MiB while blocked, preserved head+tail (`END_SENTINEL`), **0 leftover spill files** in `XDG_RUNTIME_DIR`, **0.24 MiB PSS** (`241 kB`). |
| **A4. Cancel double-fork + `setsid()` orphan while app alive** | — | **PASS** — 0 survivors. |
| **A5. `SIGKILL` `pshd` mid-job** | — | **PASS** — client returned `wait_rc=2`, `submit_rc=2`, `survived_no_sigpipe=1` (safe for terminal restore). |
| **A6. `PR_SET_DUMPABLE=0` hardening** | — | **PASS** — same-UID shell received `Permission denied` on `/proc/$PSHD_PID/fd`. |
| **A7. 200-job FD-leak & PSS soak** | — | **PASS** — `open_fds: 7 → 7` (0 leaks), `pss_kb: 154 → 163 kB` (+9 KiB). |

## 2. Startup, latency, and memory measurements

Output parity: verified byte-identical between Arm 2 and Arm 3 on sorted `rg` search output (`BYTE_IDENTICAL`) and on every Podex preview sample.

### Daemon spawn + build-id handshake (`n=31`, after 5 warmups)
- **p50:** `0.443 ms` · **p95:** `0.473 ms` · **max:** `0.483 ms` (Gate D ceiling: **≤ 5–10 ms p95** — **>10× headroom**).

### `pcoder.psh` search (real `scripts/search.zsh` + `rg`, PTY `term_fd=0` in `poll()`)

| Scenario | Phase 0 TUI baseline (`zpty` + 20 ms poll) p50 / p95 | Phase 0 non-TUI direct p50 / p95 | **Arm 3 (`pshd`) p50 / p95** | Net reduction vs. TUI baseline | `pshd` PSS after bench |
| --- | ---: | ---: | ---: | ---: | ---: |
| **small_hit** (`pcoder.psh`, `tool_process_run`) | 41.3 / 61.4 ms | 18.7 / 20.4 ms | **19.5 / 20.2 ms** | **−21.8 / −41.1 ms** | `0.18 MiB` (`180 kB`) |
| **small_nomatch** (`pcoder.psh`, miss) | 41.1 / 41.1 ms | 9.1 / 10.3 ms | **10.7 / 11.6 ms** | **−30.4 / −29.5 ms** | `0.18 MiB` (`179 kB`) |
| **large_hit** (`zsh-5.9.2`, `bin_zselect`) | 61.3 / 61.5 ms | 24.1 / 33.2 ms | **25.5 / 27.5 ms** | **−35.8 / −34.0 ms** | `0.17 MiB` (`169 kB`) |

### `Podex` transcript preview (post-debounce, PTY `term_fd=0` in `poll()`, `slot="preview"`)

| Fixture | Phase 0 PTY post-debounce baseline (`zdraw 80 ms`) p50 / p95 | Phase 0 standalone cold `thread_preview.psh` p50 / p95 | **Arm 3 (`pshd`) p50 / p95** | Net reduction vs. PTY baseline | `pshd` PSS after bench |
| --- | ---: | ---: | ---: | ---: | ---: |
| **small (2.6 KiB)** | 162.7 / 162.8 ms | 5.9 / 6.4 ms | **6.2 / 6.7 ms** | **−156.5 / −156.1 ms** | `0.16 MiB` (`165 kB`) |
| **large (1.27 MiB)** | 162.8 / 162.9 ms | 16.4 / 17.3 ms | **16.4 / 16.7 ms** | **−146.4 / −146.2 ms** | `0.16 MiB` (`168 kB`) |

*Fairness note on Arm 2 timings:* In `spike_inproc.c`, because an in-process module cannot safely replace Zsh's own `SIGCHLD` handler and the spike did not wire Linux-only `pidfd_open()`, Arm 2 hit its 100 ms `poll` fallback whenever pipe EOF preceded `waitpid` (p50 ~106–125 ms; `min_ms` was `19.4 ms`, `10.4 ms`, `25.5 ms`, `6.0 ms` when `waitpid` caught exit immediately). A `pidfd`-backed Arm 2 would match Arm 3's latency floor, **but still fails all three Gate A pass/fail correctness tests (A1a, A1b, A2, A3)**—and cannot run portably on macOS/seccomp-restricted containers where `pidfd` is unavailable.

## 3. Practical lessons surfaced by the spike

1. **Zsh executes builtins with `SIGCHLD` blocked in `sigprocmask`.** Because `fork()+execve()` preserves the signal mask, `pshd` inherited a blocked `SIGCHLD` until it explicitly called `sigemptyset` + `sigprocmask(SIG_SETMASK, ...)`. Both `pshd` and its spawned children must reset their signal masks unconditionally.
2. **In-process `SIGCHLD` contention is another structural win for external `pshd`.** An external daemon owns its own `SIGCHLD` handler cleanly on both Linux and macOS without touching Zsh's job table (`Src/signals.c`).
3. **Actual `pshd` overhead is ~0.3–1.6 ms per job and 0.15–0.18 MiB PSS** — essentially indistinguishable from direct non-TUI `fork+exec` while delivering full isolation, subreaper cleanup, blocked-shell timeout/backpressure handling, and instant `poll()` wakeups.

## 4. Phase 1 verdict

**Arm 3 (`pshd` + tiny `psh` client module, with NO zygote and NO warm worker pool) clears every single pre-registered gate by wide margins:**
- **Correctness:** 100% pass on A1a, A1b, A2, A3, A4, A5, A6, A7 (Arm 2 failed A1a, A1b, A2, A3).
- **Startup:** `0.47 ms` p95 (budget ≤ 5–10 ms).
- **Memory:** `0.15–0.18 MiB` idle PSS, `0.24 MiB` after 128 MiB burst (budget ~1–2 MiB target / ≤ 5 MiB ceiling).
- **Latency:** `−22 to −41 ms` on `pcoder.psh` TUI searches and `−146 to −156 ms` on `Podex` preview (budget ≥ 15–20 ms).

**Ready for Phase 2:** Build the production `Vendor/`-pinned `pshd` repository (standalone C `pshd` + fuzz/chaos suite + tiny `psh` client module with PTY support, per-stream flow control, UTF-8/ANSI-safe boundary handling, detached-job policy, and `pidfd`/cgroup optional hardening) and migrate both apps off their `zpty`/FIFO/tempfile stacks.
