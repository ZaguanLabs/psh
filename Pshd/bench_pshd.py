#!/usr/bin/env python3
"""Repeatable throughput, latency, and PSS benchmark for pshd.

Measures (outside of builds/profilers):
  1. Idle PSS & Private_Dirty (before HTTP)
  2. Job throughput (200 sequential & 200 pipelined jobs)
  3. Bidirectional stream line throughput (20,000 lines echoed)
  4. AF_UNIX socket line throughput (10,000 lines round-trip)
  5. HTTP keep-alive request throughput (200 sequential GETs) + post-HTTP PSS
"""
import http.server
import os
import pathlib
import re
import socketserver
import statistics
import subprocess
import sys
import tempfile
import threading
import time

PSHD_BIN = sys.argv[1] if len(sys.argv) > 1 else subprocess.check_output(["psh-config", "--pshd"], text=True).strip()
MOD_DIR = sys.argv[2] if len(sys.argv) > 2 else ""
PSH_BIN = sys.argv[3] if len(sys.argv) > 3 else "psh"
BUILD_ID = sys.argv[4] if len(sys.argv) > 4 else subprocess.check_output(["psh-config", "--build-id"], text=True).strip()


def run_psh(script):
    mod_line = f'module_path=("{MOD_DIR}" $module_path)\n' if MOD_DIR else ""
    full = f'emulate -R zsh\n{mod_line}zmodload psh/pshd || exit 99\n{script}\n'
    env = dict(os.environ, PSHD_BIN=PSHD_BIN, PSHD_BUILD_ID=BUILD_ID)
    t0 = time.perf_counter()
    r = subprocess.run([PSH_BIN, "-dfc", full], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60)
    dt = (time.perf_counter() - t0) * 1000.0
    if r.returncode != 0:
        raise RuntimeError(f"rc={r.returncode} stderr={r.stderr} stdout={r.stdout}")
    return r.stdout, dt


def bench_idle_and_jobs():
    out, _ = run_psh('''
        pshd_open "$PSHD_BIN" "$PSHD_BUILD_ID" || exit 1
        pshd_stats; print -r -- "IDLE: $REPLY"
        zmodload zsh/datetime
        local t0=$EPOCHREALTIME
        local i
        for (( i=1; i<=200; i++ )); do
            pshd_submit -t 5000 -- /bin/true || exit 2
            pshd_poll -t 5000 || exit 3
        done
        local t1=$EPOCHREALTIME
        local batch_start=$EPOCHREALTIME
        local inflight=0
        for (( i=1; i<=200; i++ )); do
            pshd_submit -t 5000 -- /bin/true || exit 4
            (( inflight++ ))
            if (( inflight >= 16 )); then
                pshd_poll -t 5000 || exit 5
                (( inflight-- ))
            fi
        done
        while (( inflight > 0 )); do
            pshd_poll -t 5000 || exit 6
            (( inflight-- ))
        done
        local batch_end=$EPOCHREALTIME
        pshd_stats; print -r -- "AFTER_JOBS: $REPLY"
        printf "SEQ_MS=%.2f PIPE_MS=%.2f\\n" $(( (t1 - t0) * 1000.0 )) $(( (batch_end - batch_start) * 1000.0 ))
        pshd_close
    ''')
    m_idle = re.search(r"IDLE: .*pss_kb=(\d+) priv_dirty_kb=(\d+)", out)
    m_after = re.search(r"AFTER_JOBS: .*pss_kb=(\d+) priv_dirty_kb=(\d+)", out)
    m_t = re.search(r"SEQ_MS=([\d.]+) PIPE_MS=([\d.]+)", out)
    return {
        "idle_pss_kb": int(m_idle.group(1)),
        "idle_priv_kb": int(m_idle.group(2)),
        "after_jobs_pss_kb": int(m_after.group(1)),
        "seq_200_ms": float(m_t.group(1)),
        "pipe_200_ms": float(m_t.group(2)),
    }


def bench_stream_lines():
    out, _ = run_psh('''
        pshd_open "$PSHD_BIN" "$PSHD_BUILD_ID" || exit 1
        zmodload zsh/datetime
        pshd_stream -l -m 65536 -t 15000 -- python3 -u -c '
import sys
out = sys.stdout.buffer
for i in range(10000):
    out.write(f"line-{i:06d}\\n".encode())
out.flush()
' || exit 2
        sid=$REPLY
        local t0=$EPOCHREALTIME
        local n=0
        while true; do
            pshd_poll -t 10000 || exit 3
            if [[ $PSHD_EVENT == stream_data ]]; then
                (( n++ ))
                (( n % 256 == 0 )) && pshd_credit "$sid" 32768
            elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $sid ]]; then
                break
            fi
        done
        local t1=$EPOCHREALTIME
        pshd_stats; print -r -- "AFTER_STREAM: $REPLY"
        printf "LINES=%d MS=%.2f\\n" "$n" $(( (t1 - t0) * 1000.0 ))
        pshd_close
    ''')
    m = re.search(r"LINES=(\d+) MS=([\d.]+)", out)
    ms = re.search(r"AFTER_STREAM: .*pss_kb=(\d+)", out)
    return {"stream_10k_lines": int(m.group(1)), "stream_10k_ms": float(m.group(2)), "stream_pss_kb": int(ms.group(1))}


def bench_unix_sock():
    with tempfile.TemporaryDirectory(prefix="pshd-bench-") as td:
        sp = pathlib.Path(td) / "b.sock"
        out, _ = run_psh(f'''
            pshd_open "$PSHD_BIN" "$PSHD_BUILD_ID" || exit 1
            zmodload zsh/datetime
            pshd_listen -l -r -m 0600 "{sp}" || exit 2
            lid=$REPLY
            pshd_connect -l "{sp}" || exit 3
            cid=$REPLY
            local sc=0
            pshd_poll -t 3000 || exit 4
            [[ $PSHD_EVENT == sock_accept ]] && sc=$PSHD_CONN_ID
            local t0=$EPOCHREALTIME
            local i
            for (( i=1; i<=2000; i++ )); do
                pshd_sock_send "$cid" $'ping\\n' || exit 5
                pshd_poll -t 3000 || exit 6
                pshd_sock_send "$sc" $'pong\\n' || exit 7
                pshd_poll -t 3000 || exit 8
                if (( i % 256 == 0 )); then
                    pshd_credit "$sc" 32768
                    pshd_credit "$cid" 32768
                fi
            done
            local t1=$EPOCHREALTIME
            pshd_sock_close "$cid"
            pshd_sock_close "$sc"
            pshd_sock_close "$lid"
            printf "SOCK_2K_RT_MS=%.2f\\n" $(( (t1 - t0) * 1000.0 ))
            pshd_close
        ''')
        m = re.search(r"SOCK_2K_RT_MS=([\d.]+)", out)
        return {"sock_2k_rtt_ms": float(m.group(1))}


def bench_http_keepalive():
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        disable_nagle_algorithm = True
        def log_message(self, *a): pass
        def do_GET(self):
            body = b'{"ok":true}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            self.wfile.write(body)

    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = S(("127.0.0.1", 0), H)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        out, _ = run_psh(f'''
            pshd_open "$PSHD_BIN" "$PSHD_BUILD_ID" || exit 1
            zmodload zsh/datetime
            # Warm dlopen + first connection
            pshd_http -t 5000 "http://127.0.0.1:{port}/" || exit 2
            pshd_poll -t 5000 || exit 3
            local t0=$EPOCHREALTIME
            local i
            for (( i=1; i<=200; i++ )); do
                pshd_http -t 5000 "http://127.0.0.1:{port}/" || exit 4
                pshd_poll -t 5000 || exit 5
            done
            local t1=$EPOCHREALTIME
            pshd_stats; print -r -- "AFTER_HTTP: $REPLY"
            printf "HTTP_200_MS=%.2f\\n" $(( (t1 - t0) * 1000.0 ))
            pshd_close
        ''')
        m = re.search(r"HTTP_200_MS=([\d.]+)", out)
        mh = re.search(r"AFTER_HTTP: .*pss_kb=(\d+) priv_dirty_kb=(\d+)", out)
        return {
            "http_200_ms": float(m.group(1)),
            "http_pss_kb": int(mh.group(1)),
            "http_priv_kb": int(mh.group(2)),
        }
    finally:
        srv.shutdown()


def main():
    runs = 3
    agg = {}
    for _ in range(runs):
        res = {}
        res.update(bench_idle_and_jobs())
        res.update(bench_stream_lines())
        res.update(bench_unix_sock())
        res.update(bench_http_keepalive())
        for k, v in res.items():
            agg.setdefault(k, []).append(v)
    print(f"Benchmark ({runs} runs, median) for {PSHD_BIN}:")
    for k, vals in agg.items():
        print(f"  {k:20s}: {statistics.median(vals):.2f}  (samples: {vals})")


if __name__ == "__main__":
    main()
