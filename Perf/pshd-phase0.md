# pshd Phase 0: Trace-only cost decomposition and gate evaluation

2026-12-06 · Zero production code changed · Pre-registered criteria from [pshd-exploration.md](pshd-exploration.md)

## Provenance

- **Host:** `spurven` (Linux `6.18.60-desktop-1.mga10`, x86-64, 32 threads)
- **Installed psh:** `psh 1.0.0-rc7 (zsh 5.9.2)`, build-id `15ddcdedf365`, repo HEAD `fd744a5`
- **Reference tools:** `zsh 5.9.2 (x86_64-mageia-linux-gnu)`, `ripgrep 15.1.0`
- **App checkouts:** unmodified `Podex` (`4042748` + local changes) and `pcoder.psh` (`0d7c656` + local changes)
- **Methodology:** Timing runs, `strace` launch attribution, idle wakeup sampling (`/proc/<pid>/status` `voluntary_ctxt_switches`), and memory sampling (`/proc/<pid>/smaps_rollup`) were executed in separate passes. Cold subprocess arms were rotated per iteration after warmups. Raw scripts and JSON outputs are retained under `.work/pshd-phase0/`.

## 1. Podex transcript preview — 4-way decomposition

Fixture: 5 realistic JSONL threads (`small` 2,594 B, `medium` 130,332 B, `large` 1,330,149 B with an incomplete trailing record triggering the 1 MiB tail seek). Native `psh` output matched `python3 -IS session_store.py preview` byte-for-byte.

| Measurement | Small (2.6 KiB) p50 / p95 | Medium (127 KiB) p50 / p95 | Large (1.27 MiB) p50 / p95 |
| --- | ---: | ---: | ---: |
| **Real PTY keystroke → rendered caption** (`n=10`) | **242.7 / 242.8 ms** | — | **242.8 / 242.9 ms** |
| Intended picker debounce | 80.0 ms | 80.0 ms | 80.0 ms |
| **Cost #1: `zdraw timeout stdscr 80` + 1-read/tick blindness** | **~156.8 ms** | — | **~146.3 ms** |
| **Cost #2: Cold `psh -f` exec + module/helper setup** (`n=25`) | **3.01 / 3.54 ms** | **3.01 / 3.54 ms** | **3.01 / 3.54 ms** |
| Empty `psh -fc :` baseline (`n=25`) | 1.10 / 1.23 ms | 1.10 / 1.23 ms | 1.10 / 1.23 ms |
| **Cost #4: Warm in-process `collect_preview`** (`n=25`) | 2.38 / 2.55 ms | 4.09 / 4.40 ms | 11.83 / 12.79 ms |
| Zygote-fork proxy `$(collect_preview)` (`n=25`) | 3.20 / 3.37 ms | 4.92 / 5.20 ms | 13.67 / 14.27 ms |
| Standalone cold `psh -f thread_preview.psh` (`n=25`) | 5.88 / 6.37 ms | 7.83 / 8.10 ms | 16.44 / 17.25 ms |
| Python fallback `session_store.py preview` (`n=25`) | — | — | 19.86 / 20.89 ms |

**Key findings:**
1. **Why end-to-end preview takes 242.7 ms for a 5.9 ms job:** [models.psh](../../../../ai/zaguan/labs/podex/lib/models.psh#L196-L199) calls `pump_thread_preview; screen_tick 80`, and [thread_picker.psh](../../../../ai/zaguan/labs/podex/lib/thread_picker.psh#L93-L104) performs a single `sysread -t 0` per tick without looping to EOF. Every navigation pays **three** full 80 ms `zdraw` timeouts: (1) 80 ms debounce, (2) 80 ms sleeping past an already-exited preview child before reading its payload chunk, and (3) 80 ms sleeping again before observing EOF, calling `wait`, and redrawing.
2. **Cold `psh` setup is tiny (3.01 ms p50 / 3.54 ms p95):** A warm worker or zygote can save at most **2.7–4.6 ms**, whereas fixing event-loop readiness (`poll()` on `[terminal_fd, job_fd]`) recovers **~146–157 ms** on the exact same operation.
3. **Launch attribution (`strace`):** Opening the picker, toggling preview, pressing Down 3× rapidly (20 ms spacing), waiting, and pressing Down once more produced **7 `execve`s total** (1 launcher `psh`, 2 startup `sha256sum`, and only **3** `thread_preview.psh` launches). Debouncing already suppresses rapid-scroll launch storms.

## 2. pcoder.psh search — 4-way decomposition

Scenarios (`n=15` after 3 warmups; cold arms rotated; TUI arm exercises real `tool_search` → `tool_process_run` → `zpty` + `.pid`/`.ready`/`.status`/`.done` + `zselect -r 0 -t 2` on a real PTY):

| Scenario | TUI `zpty` + 20 ms poll p50 / p95 | Non-TUI cold `search.zsh` p50 / p95 | **Cost #1: TUI `zpty`/poll overhead** | **Cost #2: `psh -df` setup only** | **Cost #3: Direct `rg`** | **Cost #4: Zsh collect + render** | Zygote proxy p50 / p95 | Warm in-proc p50 / p95 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **small_hit** (`pcoder.psh`, `tool_process_run`, 4.7 KiB) | **41.3 / 61.4 ms** | 18.7 / 20.4 ms | **+22.6 / +41.0 ms** | **1.15 / 1.34 ms** | 3.73 / 4.76 ms | ~14.7 ms | 18.6 / 19.5 ms | 18.5 / 20.4 ms |
| **small_nomatch** (`pcoder.psh`, miss, 101 B) | **41.1 / 41.1 ms** | 9.1 / 10.3 ms | **+32.0 / +30.8 ms** | **1.07 / 1.20 ms** | 3.81 / 4.53 ms | ~4.5 ms | 8.9 / 9.8 ms | 8.3 / 9.4 ms |
| **large_hit** (`zsh-5.9.2`, `bin_zselect`, 686 B) | **61.3 / 61.5 ms** | 24.1 / 33.2 ms | **+37.2 / +28.3 ms** | **1.38 / 1.48 ms** | 17.72 / 25.27 ms | ~4.8 ms | 23.5 / 24.5 ms | 22.6 / 23.9 ms |
| **large_broad** (`zsh-5.9.2`, `queue_signals`, 6.2 KiB) | **402.9 / 402.9 ms** | 367.5 / 377.0 ms | **+35.3 / +25.9 ms** | **1.41 / 1.55 ms** | 19.32 / 21.89 ms | **~347 ms** | 371.5 / 385.1 ms | 376.4 / 388.5 ms |

**Key findings:**
1. **Cost #1 (`zpty` + tempfile handshake + 20 ms `zselect` polling) dominates avoidable latency:** Removing it saves **+22.6 to +37.2 ms p50 (+25.9 to +41.0 ms p95)** on *every* TUI search and tool launch, quantized in 20 ms steps (41 ms, 61 ms, 403 ms).
2. **Cost #2 (`psh -df` exec + `.zwc` source setup) is negligible (1.07–1.41 ms p50 / 1.20–1.55 ms p95):** Zygote or warm in-process execution saves **< 1.5 ms** across all four scenarios.
3. **Launch attribution (`strace` over 3 searches):** Exactly 2 `execve`s per search (`psh -df scripts/search.zsh` + `rg`); TUI mode adds 1 `zpty` `clone`, 5 tempfiles (`.pid`/`.ready`/`.out`/`.status`/`.done`), and at least two 20 ms poll ticks per job.
4. **Separate finding (out of `pshd` scope):** On `large_broad` (`queue_signals`), `rg` takes 19.3 ms while Zsh `_search_collect`/`_search_render` takes ~347 ms. That is pure in-script work, unrelated to startup or supervision.

## 3. Idle wakeups, memory baseline (`smaps_rollup` PSS) and supervision LoC

- **Idle wakeups** (unperturbed `/proc/<pid>/status` `voluntary_ctxt_switches` over 2.0 s):
  - Podex idle composer: **13.0 wakeups/s** (80 ms `zdraw` timeout)
  - Podex idle picker (preview settled): **13.0 wakeups/s**
  - pcoder.psh idle TUI: **10.5 wakeups/s**
- **Baseline resident memory (`smaps_rollup`):**
  - Podex idle composer (1 proc): **7.52 MiB PSS** (3.32 MiB Private_Dirty, 14.86 MiB RSS, 108.22 MiB VmSize)
  - Podex idle picker (1 proc): **6.35 MiB PSS** (0.67 MiB Private_Dirty, 15.47 MiB RSS, 108.95 MiB VmSize)
  - pcoder.psh idle TUI (2 procs incl. relay): **5.61 MiB PSS** (3.03 MiB Private_Dirty, 12.54 MiB RSS, 184.15 MiB VmSize)
  - Minimal C `poll()` daemon reference: **0.11 MiB PSS** (0.10 MiB Private_Dirty, 1.23 MiB RSS) — well inside the ~1–2 MiB target / ≤ 5 MiB ceiling.
  - Preloaded `psh` zygote reference (`system`/`stat`/`zselect`/`zjson`): **0.92 MiB PSS** (0.62 MiB Private_Dirty, 4.21 MiB RSS).
- **Duplicated supervision shell inventory (Gate B baseline):**
  - `Podex`: [processes.psh](../../../../ai/zaguan/labs/podex/lib/processes.psh) (322 lines), [thread_picker.psh](../../../../ai/zaguan/labs/podex/lib/thread_picker.psh) (~50 lines preview controller), [permissions.psh](../../../../ai/zaguan/labs/podex/lib/permissions.psh#L108-L160) (`sandbox_patch`, 53 lines)
  - `pcoder.psh`: [process.zsh](../../../../ai/zaguan/labs/pcoder.psh/lib/process.zsh) (179 lines), [tasks.zsh](../../../../ai/zaguan/labs/pcoder.psh/lib/tasks.zsh) (240 lines), [terminal.zsh](../../../../ai/zaguan/labs/pcoder.psh/lib/terminal.zsh#L478-L488) (poll shim)
  - Total: **~800+ lines** of duplicated `zpty` keepalive leaders, per-job `mkfifo`, tempfile handshakes, and fixed-tick polling.

## 4. Decision against pre-registered kill criteria

| Pre-registered gate | Threshold | Phase 0 result | Verdict |
| --- | --- | --- | --- |
| **Zygote / warm `psh` worker pool** | ≥ 15–20 ms reducible p95 from `psh` startup | **1.1–3.5 ms** (`pcoder`: 1.1–1.5 ms; `Podex`: 3.0–3.5 ms) | **KILL.** Do not build a zygote or warm worker pool. Eliminates Zsh state hygiene, `.zwc` staleness, zygote PSS, and macOS CoreFoundation-fork risk. |
| **Supervision + unified `poll()` latency** | ≥ 15–20 ms reducible p95 (incl. post-debounce) | **+146–157 ms** on Podex preview; **+26–41 ms** p95 on every pcoder TUI search | **PASS (decisive).** Cost #1 is the dominant user-visible bottleneck on both apps. |
| **Supervision dedup & robustness** | Retire `zpty`/FIFO/tempfile stacks across both apps | ~800 lines across 5 files; 10.5–13.0 idle wakeups/s → ~0 | **PASS.** |
| **Daemon memory headroom** | ~1–2 MiB target / ≤ 5 MiB ceiling PSS | Minimal C `poll()` reference is **0.11 MiB PSS** | **PASS (headroom confirmed).** |
| **External `pshd` vs. in-process native module** | Pass/fail: (1) app-`SIGKILL` cleanup, (2) blocked-shell timeout/drain enforcement; ≤ 5–10 ms spawn+handshake | **Advance to Phase 1 spike** to test both arms head-to-head. | **PROCEED TO PHASE 1.** |
