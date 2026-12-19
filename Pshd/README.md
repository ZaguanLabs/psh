# pshd — Unified Per-Invocation I/O & Process Runtime for psh

`pshd` is a single-threaded, per-invocation C runtime bundled as an integral part of `psh` (`libexec/pshd`, discovered via `psh-config --pshd`), paired with the opt-in native client module `psh/pshd` ([Src/Modules/psh_pshd.c](../Src/Modules/psh_pshd.c)).

Instead of spawning extra `psh` helper subshells for subprocess supervision, MCP/ACP stdio brokers, `AF_UNIX`/TCP relay listeners, in-shell HTTP/1.1 servers, `inotifywait` file watchers, timer loops, sandboxing, or async HTTP/SSE/WebSocket connections, one tiny `pshd` process (~139 KiB binary, ~255 KiB idle PSS / 124 KiB Private_Dirty before HTTP/WS/PCRE2, linking only `libc.so.6`) multiplexes all workloads over Linux `epoll(7)` (with POSIX `poll(2)` fallback) using dynamically grown high-scale tables (up to 1024 jobs, 1024 sockets, 1024 timers, 1024 watches, 256 HTTP, 256 WebSockets, 4096 KV entries, 1024 subscriptions, 512 locks, 128 leased clients; 0 bytes allocated when idle).

## Entrypoints & zero-boilerplate ergonomics

1. **Auto-bootstrap (zero boilerplate):**
   `psh/pshd` compiles in the exact build-paired `PSHD_DEFAULT_BIN` and `PSHD_DEFAULT_BUILD_ID` (`Src/psh_pshd_defaults.h`, generated per release by `Packaging/build.py`). Scripts simply run `zmodload psh/pshd` and call any `pshd_*` builtin — `pshd` auto-starts on first use.
2. **Single-entry launcher (`pshd run`):**
   ```sh
   "$(psh-config --pshd)" run [--psh psh] [-u SECRET_VAR]... -- script.psh [args...]
   ```
   Forks the daemon with a pre-connected socket (`PSHD_INHERITED_FD`, zero handshake RTT) and `exec`s the script in the foreground process so controlling TTY, terminal PGID, signals, and exit code stay native. On script exit (even `SIGKILL`), `pshd` tears down all active jobs, streams, sockets, timers, watchers, HTTP transfers, and WebSockets cleanly.
3. **Explicit open & scoped child leases (`pshd_open`, `pshd_lease`, `pshd_attach`):**
   Explicit `pshd_open [-u VAR]... [pshd_bin build_id]` remains supported for custom credential scrubbing or testing. The primary client can mint scoped child sockets via `SCM_RIGHTS` (`pshd_lease` → `PSHD_LEASE_FD`, attached by children via `pshd_attach`) without spawning extra daemons.

## Unified subsystems (protocol v5)

1. **Supervised jobs, PTYs, DAGs, pools & Linux sandboxing (`pshd_submit`, `pshd_exec`, `pshd_send`, `pshd_signal`, `pshd_resize`, `pshd_pty_screen`, `pshd_cancel`, `pshd_wait`):**
   - Linux `clone(CLONE_VM|CLONE_VFORK)` fast spawning (−51% post-`libcurl` spawn latency), `pidfd_open` zero-latency reaping, and `wait4` rusage telemetry (`PSHD_UTIME_US`, `PSHD_STIME_US`, `PSHD_MAXRSS_KB`, `PSHD_DURATION_MS`).
   - Monotonic debounce (`-d`), latest-wins slot superseding (`-s`), concurrency pools (`-q pool[:N]`), DAG dependencies (`--after` / `--after-ok` with automatic multi-hop cascade cancel), clean-room env (`-E`), binary `--stdin`/`--stdin-file`, zero-copy `SCM_RIGHTS` `memfd` payloads up to 16 MiB, arbitrary PGID signals (`pshd_signal`), timeouts + grace (`-t`, `-g`), and UTF-8 / ANSI CSI+OSC safe truncation.
   - Unprivileged Linux sandboxing: Landlock filesystem rulesets (`--landlock-ro`, `--landlock-rw`, `--landlock-exec`), seccomp BPF `--no-net` (denies `AF_INET`/`AF_INET6`/`AF_PACKET` with `EACCES`, keeps `AF_UNIX`), and per-job `--mem-max`, `--cpu-max`, `--nofile-max`, `--nproc-max`.
   - Opt-in headless VT100/ANSI PTY screen buffer (`--vterm` + `pshd_pty_screen [-a] [-d]`): UTF-8 wide chars, 24-bit RGB SGR, primary + alternate screen (`?1049h/l`), OSC 0/2 title, dirty row tracking, resize, and automatic DSR/DA1/DA2 query replies.
2. **Long-lived bidirectional child streams (`pshd_stream`):**
   - Non-blocking stdin/stdout/stderr pipes with raw chunk, `-l` `\n`-delimited, `-0` NUL-delimited, or `--content-length` (LSP/MCP/ACP) framing (`pshd_send -L`), `-S` separate stderr, OS pipe backpressure via `pshd_credit`, and clean EOF via `pshd_send <id> -e`.
3. **`AF_UNIX` / TCP sockets & lightweight HTTP/1.1 server (`pshd_listen`, `pshd_connect`, `pshd_sock_send`, `pshd_sock_close`, `pshd_http_reply`):**
   - `AF_UNIX` and `tcp://host:port` (IPv4/IPv6, ephemeral `:0` reporting `PSHD_LISTEN_PORT` and `PSHD_PEER_ADDR`), raw / `-l` / `-0` / `--content-length` framing, `-U` same-UID `SO_PEERCRED` enforcement, `-e` half-close, and zero-fork in-shell HTTP/1.1 server mode (`pshd_listen --http` → `http_req` + `pshd_http_reply`).
4. **Lazy-`dlopen` `libcurl` async HTTP / SSE & WebSockets (`pshd_http`, `pshd_ws_open`, `pshd_ws_send`, `pshd_ws_close`):**
   - Zero link-time `libcurl` dependency (`ldd libexec/pshd` links only `libc.so.6`) and 0 bytes `libcurl`/TLS PSS overhead until the first HTTP or WebSocket call (`PSHD_CAP_HTTP_LOADED` bit 4, `PSHD_CAP_WS` bit 32).
   - Direct `epoll`/`poll` integration via `curl_multi_socket_action()` with automatic HTTP/1.1 & HTTP/2 connection pooling, `--proxy`, `--noproxy`, `--compressed`, native WHATWG `--sse` (`http_sse` event coalescing `event:`/`id:`/`retry:`/multi-line `data:`), bidirectional zero-copy `memfd` bodies up to 16 MiB, streaming uploads (`-f`) & downloads (`-o`), `-I` (`HEAD`), and instant mid-stream `pshd_cancel` with automatic stale-frame drain.
   - WebSockets support `ws://`, `wss://`, `--unix-socket`, non-blocking handshake, text/binary/ping frames, RFC 6455 fragment reassembly, automatic `PONG`, and clean close codes.
5. **Native timers (`pshd_timer`), recursive `inotify` watcher (`pshd_watch -R`), & native file search (`pshd_search`):**
   - O(log N) min-heap monotonic one-shot/repeating timers with debounce slots (0 extra FDs).
   - Lazy Linux `inotify` watcher supporting single paths or recursive directory trees (`-R --ignore a,b`, auto-watching newly created subdirectories) with coalescing debounce (`-d ms`).
   - Native `openat` directory walker & fast content search (`pshd_search`) respecting `.gitignore`, `-g` globs, `--ignore`, binary skipping, fast literal search, and lazy-`dlopen` `libpcre2-8.so.0` JIT regex (`-r`, 0 B mapped when unused).
6. **Cross-client reactive KV, Pub/Sub event bus & lease-scoped locks (`pshd_kv`, `pshd_pub`, `pshd_sub`, `pshd_unsub`, `pshd_lock`):**
   - In-memory KV (`get`/`set`/`del`/`cas`/`keys`/TTL) automatically publishing `kv:<key>` events on mutation; exact and prefix (`*`) Pub/Sub across leased clients; FIFO lease-scoped locks with timeouts and automatic crash-proof handoff on client disconnect/SIGKILL.

## Builtin summary (`zmodload psh/pshd` — 33 builtins)

| Builtin | Purpose |
| --- | --- |
| `pshd_open [-u VAR]... [pshd_bin build_id]` | Explicitly start `pshd` (optional — auto-bootstraps on first use). Sets `PSHD_FD`, `PSHD_PID`, `PSHD_CAPS`. |
| `pshd_lease` | Mint a scoped child socket via `SCM_RIGHTS`; sets inheritable `PSHD_LEASE_FD`. |
| `pshd_attach <fd>` | Attach a child/delegate shell to an inherited `PSHD_LEASE_FD`. |
| `pshd_submit [opts] -- argv...` | Submit supervised job or PTY (`-c -o -t -g -d -m -f -s -e -u -p -D -S -P -I -F`); sets `REPLY`. |
| `pshd_exec [opts] -- argv...` | One-shot submit + wait (`pshd_submit` options); sets `REPLY=$PSHD_OUTPUT`, propagates decoded exit/signal/timeout code, preserves other queued events. |
| `pshd_stream [opts] -- argv...` | Start long-lived bidirectional child stream (`-c -t -g -m -f -e -u -S -l`); sets `REPLY`. |
| `pshd_listen [-m mode] [-l] [-r] [-U] [-c max_chunk] <path>` | Bind & listen on an `AF_UNIX` stream socket; sets `REPLY`. |
| `pshd_connect [-l] [-c max_chunk] <path>` | Non-blocking `AF_UNIX` client connection; sets `REPLY`. |
| `pshd_sock_send <conn_id> [-e] [data]` | Queue non-blocking bytes to a socket (with optional `-e` `SHUT_WR` half-close). |
| `pshd_sock_close <id>` | Close listener (unlinking socket file) or connection. |
| `pshd_http_reply <conn_id> [-s code] [-H hdr]... [-c] [body]` | Send an HTTP/1.1 response on a `--http` listener connection. |
| `pshd_http [opts] <url>` | Async HTTP/HTTPS/SSE/HEAD/file transfer (`-X -H -d -f/--data-file -o -t --connect-timeout -m -s -l --sse --proxy --noproxy --compressed -I -L -k --cacert --unix-socket`); sets `REPLY`. |
| `pshd_ws_open [opts] <ws\|wss url>` | Non-blocking WebSocket connection (`-H -t --connect-timeout -m -k --cacert --unix-socket`); sets `REPLY`. |
| `pshd_ws_send <ws_id> [-b] [-p] [data]` | Queue non-blocking text, binary (`-b`), or ping (`-p`) WebSocket frame. |
| `pshd_ws_close <ws_id> [code]` | Send RFC 6455 close frame (default 1000) and close WebSocket. |
| `pshd_timer [-r] [-s slot] <delay_ms> [tag]` | Schedule one-shot or repeating monotonic timer (named `-s` replaces existing slot); sets `REPLY`. |
| `pshd_watch [-R] [--ignore a,b] [-d debounce_ms] <path>` | Watch a file, directory, or recursive directory tree (`-R`) for changes (lazy Linux `inotify`); sets `REPLY`. |
| `pshd_unwatch <watch_id>` | Remove a filesystem watch (`pshd_cancel <watch_id>` also works). |
| `pshd_search [-r] [-i] [-l] [-g glob] [-m max] [--ignore a,b] <root> [pattern]` | Native `openat` directory walk & literal / lazy-`dlopen` PCRE2 (`-r`) search respecting `.gitignore`; sets `reply`, `PSHD_SEARCH_MATCHES`, `PSHD_SEARCH_FILES`. |
| `pshd_kv get\|set\|del\|cas\|keys ...` | Cross-client in-memory reactive KV store (optional `-t ttl_ms`; mutations publish `kv:<key>`). |
| `pshd_pub <topic> [payload]` | Publish an event to all matching subscribers; sets `REPLY` to delivery count. |
| `pshd_sub <pattern>` / `pshd_unsub <sub_id>` | Subscribe to exact or prefix (`*`) topics (`PSHD_EVENT=pub`, `PSHD_TOPIC`, `PSHD_OUTPUT`). |
| `pshd_lock acquire [-t ms]\|try\|release <name>` | Lease-scoped mutual exclusion locks with FIFO queueing and automatic handoff on disconnect/SIGKILL. |
| `pshd_pty_screen [-a] [-d] <job_id>` | Snapshot a `--vterm` PTY's rendered UTF-8/ANSI screen grid, cursor, title, alt-screen state, and dirty rows. |
| `pshd_poll [-i fd]... [-I id[,id...]]... [-b arr [-n max]] [-t ms]` | Unified poll with C-side `-I` ID demux and `-b` batch drain over `pshd` + external FDs (`0`=event, `3`=fd, `4`=timeout, `2`=dead). |
| `pshd_wait <id> [-t timeout_ms]` | Wait for `<id>`'s terminal event (`done`, `http_done`, `sock_closed`, `ws_closed`, `timer`), keeping other queued events in FIFO order for `pshd_poll`. |
| `pshd_send <id> [-e] [data]` | Queue non-blocking stdin/PTY bytes to a job or stream (optional `-e` EOF). |
| `pshd_signal <id> <SIG>` | Send a signal (`INT`, `TERM`, `HUP`, `USR1`, `STOP`, `CONT`, or number) to a running job/stream's PGID. |
| `pshd_resize <id> <rows> <cols>` | Resize a live PTY job (`TIOCSWINSZ`). |
| `pshd_credit <id> <bytes>` | Replenish streaming byte credits (job progress, bidir stream, socket, HTTP/SSE, or WebSocket). |
| `pshd_cancel <id> [-g]` | Cancel job, stream, HTTP request, WebSocket, timer, or watch (`-g`: graceful `SIGTERM` → `grace_ms` → `SIGKILL` for jobs). |
| `pshd_stats` | Flight-recorder stats (`clients`, `active`, `socks`, `http`, `ws`, `timers`, `watches`, `open_fds`, `caps`, `pss_kb`, `priv_dirty_kb`, recent traces) in `REPLY`. |
| `pshd_close` | Close connection and (for primary client) cleanly reap `pshd`. |

Autoloadable ZLE helpers (`autoload -Uz pshd_zle_attach pshd_zle_detach`):
- `pshd_zle_attach <callback_fn>` attaches `$PSHD_FD` to `zle -F` so async `pshd` events invoke `<callback_fn>` automatically while editing a prompt.
- `pshd_zle_detach` removes the `zle -F` handler cleanly.

## Hardening & same-UID threat model

- **Process isolation:** `setpgid(0, 0)` isolates `pshd` from terminal `SIGINT`; inherited `sigprocmask` is cleared (Zsh runs builtins with `SIGCHLD` blocked); `PR_SET_DUMPABLE=0` (Linux) / `PT_DENY_ATTACH` + `RLIMIT_CORE=0` (macOS) blocks same-UID children from inspecting `/proc/<pshd_pid>/fd`, `/proc/<pshd_pid>/environ`, or attaching `ptrace`.
- **Credential scrubbing:** Common API keys (`CODEX_API_KEY`, `CODEX_ACCESS_TOKEN`, `OPENAI_API_KEY`, `ANTHROPIC_API_KEY`, `AWS_SECRET_ACCESS_KEY`, `AWS_SESSION_TOKEN`) plus any `-u VAR` names are scrubbed from `pshd`'s environment on startup; per-job env deltas are explicit; HTTP/WS headers & bodies are wiped immediately with `pshd_secure_wipe()`.
- **Same-UID signals:** An *unsandboxed* same-UID child can still signal `pshd` if it discovers the PID. A *sandboxed* child (e.g. PID namespace / seccomp) cannot. If `pshd` is killed, the client receives clean EOF (`rc=2`, `PSHD_EVENT=dead`, never `SIGPIPE`), restores its terminal, and exits cleanly.

## Building, testing, and benchmarking

```sh
make -C Pshd test
python3 Pshd/bench_pshd.py
```
