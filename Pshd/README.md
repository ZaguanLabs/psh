# pshd — Unified Per-Invocation I/O & Process Runtime for psh

`pshd` is a single-threaded, per-invocation C runtime bundled as an integral part of `psh` (`libexec/pshd`, discovered via `psh-config --pshd`), paired with the opt-in native client module `psh/pshd` ([Src/Modules/psh_pshd.c](../Src/Modules/psh_pshd.c)).

Instead of spawning extra `psh` helper subshells for subprocess supervision, MCP/ACP stdio brokers, `AF_UNIX` relay listeners, `inotifywait` file watchers, timer loops, or async HTTP/SSE/WebSocket connections, one tiny `pshd` process (~195 KiB idle PSS before HTTP/WS, linking only `libc.so.6`) multiplexes all workloads over Linux `epoll(7)` (with POSIX `poll(2)` fallback) using dynamically grown high-scale tables (up to 1024 jobs, 1024 sockets, 1024 timers, 1024 watches, 256 HTTP, 256 WebSockets, 128 leased clients; 0 bytes allocated when idle).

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

## Unified subsystems (protocol v4)

1. **Supervised jobs & PTYs (`pshd_submit`, `pshd_send`, `pshd_signal`, `pshd_resize`, `pshd_cancel`, `pshd_wait`):**
   - Monotonic debounce (`-d`), latest-wins slot superseding (`-s`), explicit cancel (`PSHD_CANCELLED=1`, `PSHD_EXIT=130`), arbitrary PGID signal delivery (`pshd_signal <id> INT|TERM|HUP|USR1|STOP|CONT|...`), timeouts + `SIGTERM`/`SIGKILL` grace (`-t`, `-g`), `RLIMIT_FSIZE` (`-f`), detached mode (`-D`), separate stderr (`-S`), streaming progress (`-P`), interactive PTYs (`-p ROWSxCOLS`), direct O(1)-RAM stdout-to-file capture (`-o <path>`, reporting `PSHD_BYTES`), and UTF-8 / ANSI CSI+OSC safe head+tail truncation ([Pshd/src/utf8_ansi.h](src/utf8_ansi.h)) with lazy tail allocation.
   - PID-reuse-safe PGID teardown via POSIX `waitid(P_ALL, ..., WEXITED | WNOHANG | WNOWAIT)` → `kill(-pid, SIGKILL)` → `waitpid(pid)`, plus Linux `PR_SET_CHILD_SUBREAPER=1` (with clean PGID fallback where unavailable).
2. **Long-lived bidirectional child streams (`pshd_stream`):**
   - Non-blocking stdin/stdout/stderr pipes with raw chunk or `-l` `\n`-delimited line framing, `-S` separate stderr (`PSHD_STREAM=stdout|stderr`), OS pipe backpressure via `pshd_credit`, coalescing flat outbound queues (~510k lines/sec), and clean EOF via `pshd_send <id> -e`.
3. **`AF_UNIX` socket listeners & connections (`pshd_listen`, `pshd_connect`, `pshd_sock_send`, `pshd_sock_close`):**
   - Raw or `-l` line-delimited framing, `0600` default permissions (`-m`), `-r` stale socket unlink, `-U` same-UID peer enforcement via `SO_PEERCRED` (`PSHD_PEER_PID`, `PSHD_PEER_UID` on `sock_accept`), non-blocking send queue with `-e` (`SHUT_WR`) half-close + `sock_eof` event on peer half-close, credit flow control, automatic listener unlink on close/exit, and scoped client ownership.
4. **Lazy-`dlopen` `libcurl` async HTTP / SSE & WebSockets (`pshd_http`, `pshd_ws_open`, `pshd_ws_send`, `pshd_ws_close`):**
   - Zero link-time `libcurl` dependency (`ldd libexec/pshd` links only `libc.so.6`) and 0 bytes `libcurl`/TLS PSS overhead until the first HTTP or WebSocket call (`PSHD_CAP_HTTP_LOADED` bit 4, `PSHD_CAP_WS` bit 32).
   - Direct `epoll`/`poll` integration via `curl_multi_socket_action()` with automatic HTTP/1.1 & HTTP/2 connection pooling.
   - HTTP supports buffered responses, `-s` raw chunk streaming & `-l` SSE line streaming with byte-accurate `CURL_WRITEFUNC_PAUSE` / `curl_easy_pause` TCP backpressure via `pshd_credit`, `-I` (`HEAD`), `--connect-timeout <ms>`, `-f|--data-file <path>` streaming uploads (no frame size limit), `-o <path>` streaming downloads to disk in O(1) RAM, `-X`, `-H`, `-d`, `-t`, `-L`, `-k`, `--cacert`, `--unix-socket`, and instant mid-stream `pshd_cancel`.
   - WebSockets support `ws://`, `wss://` (`--cacert` / `-k`), `--unix-socket`, non-blocking handshake (`ws_open`), text & binary NUL-safe frames (`-b`, `-p`), RFC 6455 multi-fragment message reassembly, automatic `PONG` reply to server `PING`, non-blocking outbound frame queues, credit flow control, and clean close codes (`ws_closed`, `PSHD_WS_CODE`).
   - Credentials (`Authorization` headers, request bodies) travel only over the private `socketpair(2)`, never enter `environ`, and are wiped immediately with `pshd_secure_wipe()`.
5. **Native monotonic timers (`pshd_timer`) & lazy Linux `inotify` watcher (`pshd_watch`, `pshd_unwatch`):**
   - One-shot or drift-free repeating (`-r`) timers with optional named debounce slot (`-s slot`) — 0 extra FDs, 0 idle bytes.
   - Lazy `inotify_init1(IN_NONBLOCK | IN_CLOEXEC)` initialized on first `pshd_watch` (`PSHD_CAP_WATCH` bit 8) with optional per-watch coalescing debounce (`-d ms`), shared-`wd` reference safety, and portable `PSHD_WATCH_MASK` (`modify,create,delete,move,attrib,self`).

## Builtin summary (`zmodload psh/pshd` — 25 builtins)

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
| `pshd_http [opts] <url>` | Async HTTP/HTTPS/SSE/HEAD/file transfer (`-X -H -d -f/--data-file -o -t --connect-timeout -m -s -l -I -L -k --cacert --unix-socket`); sets `REPLY`. |
| `pshd_ws_open [opts] <ws\|wss url>` | Non-blocking WebSocket connection (`-H -t --connect-timeout -m -k --cacert --unix-socket`); sets `REPLY`. |
| `pshd_ws_send <ws_id> [-b] [-p] [data]` | Queue non-blocking text, binary (`-b`), or ping (`-p`) WebSocket frame. |
| `pshd_ws_close <ws_id> [code]` | Send RFC 6455 close frame (default 1000) and close WebSocket. |
| `pshd_timer [-r] [-s slot] <delay_ms> [tag]` | Schedule one-shot or repeating monotonic timer (named `-s` replaces existing slot); sets `REPLY`. |
| `pshd_watch [-d debounce_ms] <path>` | Watch a file or directory for filesystem changes (lazy Linux `inotify`); sets `REPLY`. |
| `pshd_unwatch <watch_id>` | Remove a filesystem watch (`pshd_cancel <watch_id>` also works). |
| `pshd_poll [-i fd]... [-t timeout_ms]` | Unified poll over `pshd` + external FDs: `0`=event (`done`, `progress`, `stream_data`, `sock_accept`, `sock_data`, `sock_eof`, `sock_closed`, `http_head`, `http_data`, `http_done`, `ws_open`, `ws_msg`, `ws_closed`, `timer`, `watch`), `3`=`fd`, `4`=`timeout`, `2`=`dead`. |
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
