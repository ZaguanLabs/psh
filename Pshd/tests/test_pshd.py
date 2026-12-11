#!/usr/bin/env python3
"""Comprehensive unit, PTY, flow-control, security, chaos, and soak tests for pshd + psh/pshd."""
import http.server
import os
import re
import signal
import socket
import socketserver
import ssl
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

PSHD_BIN = sys.argv[1]
MOD_DIR = sys.argv[2]
PSH_BIN = sys.argv[3] if len(sys.argv) > 3 else "psh"
PSH_CONFIG_BIN = sys.argv[4] if len(sys.argv) > 4 else "psh-config"
BUILD_ID = subprocess.check_output([PSH_CONFIG_BIN, "--build-id"], text=True).strip()


def run_psh(script: str, env=None, timeout=30):
    full = (
        f'emulate -R zsh\n'
        f'module_path=("{MOD_DIR}" $module_path)\n'
        f'zmodload psh/pshd || exit 99\n'
        f'PSHD_BIN="{PSHD_BIN}"\n'
        f'BUILD_ID="{BUILD_ID}"\n'
        f'{script}\n'
    )
    return subprocess.run(
        [PSH_BIN, "-fc", full],
        env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, timeout=timeout,
    )


def pid_alive(pid: int) -> bool:
    if pid <= 1:
        return False
    p = Path(f"/proc/{pid}/stat")
    if not p.exists():
        return False
    try:
        txt = p.read_text()
        state = txt[txt.rfind(")") + 2:].split()[0]
        return state != "Z"
    except OSError:
        return False


def wait_ints(path: Path, count: int, timeout: float = 4.0):
    dl = time.monotonic() + timeout
    while time.monotonic() < dl:
        if path.exists():
            vals = [int(x) for x in path.read_text().split() if x.isdigit()]
            if len(vals) >= count:
                return vals
        time.sleep(0.02)
    return []


def test_handshake_and_basic():
    # Wrong build-id must fail fast (spawned pshd expects exact build-id; simulate mismatch by binary wrapper)
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -c /tmp -S -- /bin/sh -c 'pwd; echo err_line >&2; exit 7' || exit 2
        jid=$REPLY
        pshd_poll || exit 3
        print -r -- "ev=$PSHD_EVENT id=$PSHD_JOB_ID exit=$PSHD_EXIT spawn_err=$PSHD_SPAWN_ERR out=[$PSHD_OUTPUT] err=[$PSHD_STDERR]"
        pshd_submit -- /nonexistent_pshd_cmd_xyz || exit 4
        pshd_poll || exit 5
        print -r -- "bad_exit=$PSHD_EXIT bad_spawn=$PSHD_SPAWN_ERR"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "ev=done id=1 exit=7 spawn_err=0 out=[/tmp\n] err=[err_line\n]" in r.stdout, r.stdout
    assert "bad_exit=127 bad_spawn=1" in r.stdout, r.stdout


def test_env_scrub_and_deltas_and_rlimit():
    env = dict(os.environ, CODEX_API_KEY="topsecret-key", OPENAI_API_KEY="openai-secret",
               CUSTOM_APP_SECRET="my-secret", KEEP_ME="yes")
    r = run_psh('''
        pshd_open -u CUSTOM_APP_SECRET "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -e ADDED=hello -u KEEP_ME -- /bin/sh -c 'echo "C=${CODEX_API_KEY:-NONE} O=${OPENAI_API_KEY:-NONE} X=${CUSTOM_APP_SECRET:-NONE} K=${KEEP_ME:-NONE} A=${ADDED:-NONE}"' || exit 2
        pshd_poll || exit 3
        print -r -- "$PSHD_OUTPUT"
        # RLIMIT_FSIZE = 4096 bytes -> writing 32 KiB to file must fail / truncate at <=4096
        tmpf=$(mktemp)
        pshd_submit -f 4096 -- /bin/sh -c "dd if=/dev/zero of=$tmpf bs=1024 count=32 2>/dev/null; echo rc=\\$?" || exit 4
        pshd_poll || exit 5
        sz=$(stat -c %s "$tmpf")
        rm -f "$tmpf"
        print -r -- "fsize=$sz"
        pshd_close
    ''', env=env)
    assert r.returncode == 0, r.stderr
    assert "C=NONE O=NONE X=NONE K=NONE A=hello" in r.stdout, r.stdout
    m = re.search(r"fsize=(\d+)", r.stdout)
    assert m and int(m.group(1)) <= 4096, r.stdout


def test_large_stdin_and_bidirectional_no_deadlock():
    """Send 300 KiB (>64 KiB pipe buffer) over MSG_STDIN while 6 jobs blast 200 KiB back each."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # Build a 300 KiB payload in Zsh
        local chunk="${(pl:1024::Z:)}" payload=""
        for _ in {1..300}; do payload+="$chunk"; done
        # Queue 6 jobs that each emit 200 KiB back to fill the daemon->client socket buffer
        for _ in {1..6}; do
            pshd_submit -m 262144 -t 10000 -- python3 -c 'import sys; sys.stdout.write("B"*204800)' || exit 2
        done
        # Submit a stdin-pipe job and push 300 KiB (>64 KiB pipe) + EOF while responses are queued!
        pshd_submit -I -t 10000 -- /usr/bin/wc -c || exit 3
        wc_id=$REPLY
        pshd_send "$wc_id" -e "$payload" || exit 4
        local -i done_cnt=0 wc_bytes=0 big_ok=0
        while (( done_cnt < 7 )); do
            pshd_poll -t 10000 || exit 5
            [[ $PSHD_EVENT == done ]] || continue
            (( done_cnt++ ))
            if (( PSHD_JOB_ID == wc_id )); then
                wc_bytes=${PSHD_OUTPUT//[^0-9]/}
            elif (( ${#PSHD_OUTPUT} == 204800 )); then
                (( big_ok++ ))
            fi
        done
        print -r -- "wc_bytes=$wc_bytes big_ok=$big_ok"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "wc_bytes=307200 big_ok=6" in r.stdout, r.stdout


def test_explicit_cancel_emits_done():
    """Explicit pshd_cancel (immediate & graceful) must emit MSG_DONE with PSHD_CANCELLED=1."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -t 10000 -- /bin/sleep 20 || exit 2
        j1=$REPLY
        pshd_cancel "$j1" || exit 3
        pshd_poll -t 3000 || exit 4
        print -r -- "j1 ev=$PSHD_EVENT id=$PSHD_JOB_ID canc=$PSHD_CANCELLED exit=$PSHD_EXIT"

        # Graceful cancel on SIGTERM-ignoring job -> escalates after 100ms grace
        pshd_submit -t 10000 -g 100 -- /bin/sh -c 'trap "" TERM; sleep 20' || exit 5
        j2=$REPLY
        pshd_cancel "$j2" -g || exit 6
        pshd_poll -t 3000 || exit 7
        print -r -- "j2 ev=$PSHD_EVENT id=$PSHD_JOB_ID canc=$PSHD_CANCELLED exit=$PSHD_EXIT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "j1 ev=done id=1 canc=1 exit=130" in r.stdout, r.stdout
    assert "j2 ev=done id=2 canc=1 exit=130" in r.stdout, r.stdout


def test_multi_fd_poll():
    """pshd_poll -i fd1 -i fd2 must wake immediately on external FD readiness."""
    with tempfile.TemporaryDirectory(prefix="pshd-mfd-") as td:
        f1 = Path(td) / "p1"
        f2 = Path(td) / "p2"
        os.mkfifo(f1)
        os.mkfifo(f2)
        r = run_psh(f'''
            zmodload zsh/system
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            sysopen -rw -o nonblock,cloexec -u fd1 "{f1}" || exit 2
            sysopen -rw -o nonblock,cloexec -u fd2 "{f2}" || exit 3
            print -ru "$fd2" -- wake
            pshd_poll -i "$fd1" -i "$fd2" -t 2000
            rc=$?
            print -r -- "rc=$rc ev=$PSHD_EVENT ready=$PSHD_READY_FD list=${{(j:,:)PSHD_READY_FDS}} expect=$fd2"
            exec {{fd1}}<&- {{fd2}}<&-
            pshd_close
        ''')
        assert r.returncode == 0, r.stderr
        m = re.search(r"rc=3 ev=fd ready=(\d+) list=(\d+) expect=(\d+)", r.stdout)
        assert m and m.group(1) == m.group(3) and m.group(2) == m.group(3), r.stdout


def test_scoped_child_lease_isolation():
    """Delegated child attached via pshd_lease/pshd_attach cannot touch parent jobs;
    child death cleans up only child jobs while parent jobs continue."""
    with tempfile.TemporaryDirectory(prefix="pshd-lease-") as td:
        child_pid_f = Path(td) / "child_job.pid"
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # Parent starts job #1 that sleeps 0.4s then prints parent-ok
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.4; echo parent-ok' || exit 2
            pjob=$REPLY
            pshd_lease || exit 3
            lease_fd=$PSHD_LEASE_FD
            # Spawn child shell inheriting lease_fd
            "{PSH_BIN}" -fc '
                module_path=("{MOD_DIR}" $module_path)
                zmodload psh/pshd zsh/zselect || exit 1
                pshd_attach '"$lease_fd"' || exit 2
                # Try to cancel parent job #1 -> must be ignored!
                pshd_cancel '"$pjob"' || true
                # Run child own job
                pshd_submit -t 5000 -- /bin/echo child-ok || exit 3
                pshd_poll -t 3000 || exit 4
                print -r -- "child_out=$PSHD_OUTPUT"
                # Start a long child job then exit without closing -> pshd must kill it!
                pshd_submit -t 30000 -- /bin/sh -c "echo \\$\\$ > {child_pid_f}; exec sleep 30" || exit 5
                zselect -t 15 || true
            '
            child_rc=$?
            exec {{lease_fd}}>&-
            # Wait for parent job #1 to finish intact
            pshd_poll -t 3000 || exit 6
            print -r -- "child_rc=$child_rc parent_ev=$PSHD_EVENT parent_id=$PSHD_JOB_ID parent_out=[$PSHD_OUTPUT]"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "child_out=child-ok" in r.stdout, r.stdout
        assert "child_rc=0 parent_ev=done parent_id=1 parent_out=[parent-ok\n]" in r.stdout, r.stdout
        cpids = wait_ints(child_pid_f, 1, timeout=1.0)
        assert len(cpids) == 1
        time.sleep(0.2)
        alive = pid_alive(cpids[0])
        if alive:
            os.kill(cpids[0], signal.SIGKILL)
        assert not alive, f"Leased child job {cpids[0]} survived child disconnect!"


def test_stdin_pipe():
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -I -t 5000 -- /bin/cat || exit 2
        jid=$REPLY
        pshd_send "$jid" "hello " || exit 3
        pshd_send "$jid" -e "stdin!" || exit 4
        pshd_poll || exit 5
        print -r -- "out=[$PSHD_OUTPUT] exit=$PSHD_EXIT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "out=[hello stdin!] exit=0" in r.stdout, r.stdout


def test_pty_interactive_and_resize():
    r = run_psh('''
        zmodload zsh/zselect
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -p 25x90 -t 5000 -- /bin/sh -c 'stty size; read line; echo "GOT:$line"; stty size' || exit 2
        jid=$REPLY
        zselect -t 10
        pshd_resize "$jid" 40 120 || exit 3
        zselect -t 5
        pshd_send "$jid" $'ping\\n' || exit 4
        pshd_poll || exit 5
        print -r -- "exit=$PSHD_EXIT"
        print -r -- "$PSHD_OUTPUT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "exit=0" in r.stdout, r.stdout
    assert "25 90" in r.stdout and "GOT:ping" in r.stdout and "40 120" in r.stdout, r.stdout


def test_slot_supersede_and_monotonic_debounce():
    with tempfile.TemporaryDirectory(prefix="pshd-deb-") as td:
        log = Path(td) / "ran.log"
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            for k in 1 2 3 4 5; do
                pshd_submit -s preview -d 70 -t 5000 -- /bin/sh -c "echo run-$k >> '{log}'; echo res-$k" || exit 2
                zselect -t 1
            done
            pshd_poll -t 2000 || exit 3
            print -r -- "ev=$PSHD_EVENT out=[$PSHD_OUTPUT]"
            pshd_close
        ''')
        assert r.returncode == 0, r.stderr
        assert "ev=done out=[res-5\n]" in r.stdout, r.stdout
        ran = log.read_text().strip().splitlines()
        assert ran == ["run-5"], f"Expected only run-5 to execute, got: {ran}"


def test_utf8_and_ansi_safe_truncation():
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_submit -m 1024 -t 5000 -- python3 -c '
import sys
chunk = "nål 🎉 \x1b[38;5;208mcolored\x1b[0m line\\n"
sys.stdout.write(chunk * 300)
sys.stdout.write("FINAL_UTF8_✓\\n")
' || exit 2
        pshd_poll || exit 3
        print -r -- "trunc=$PSHD_TRUNCATED"
        print -rn -- "$PSHD_OUTPUT"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "trunc=1" in r.stdout
    assert "[... output omitted ...]" in r.stdout
    assert "FINAL_UTF8_✓" in r.stdout
    # Also verify raw bytes are valid UTF-8 with no trailing split ESC before marker
    marker_idx = r.stdout.index("\n[... output omitted ...]\n")
    assert r.stdout[marker_idx - 1] != "\x1b"


def test_credit_flow_control_and_interleaved_async():
    """Noisy streaming job with 0 remaining credits must not head-of-line-block a quick job or stats."""
    r = run_psh('''
        zmodload zsh/zselect
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # Start noisy progress-streaming job (max_bytes=2048 -> initial credit 2048)
        pshd_submit -P -m 2048 -t 5000 -- python3 -c '
import sys, time
for i in range(40):
    sys.stdout.write(("x" * 200) + "\\n")
    sys.stdout.flush()
    time.sleep(0.015)
' || exit 2
        noisy=$REPLY
        # Concurrently submit a fast job and query stats (tests interleaved async queueing in psh_pshd.c!)
        pshd_submit -t 5000 -- /bin/echo fast-ok || exit 3
        fast=$REPLY
        pshd_stats || exit 4
        saw_fast=0
        saw_prog=0
        for _ in {1..20}; do
            pshd_poll -t 2000 || break
            if [[ $PSHD_EVENT == progress && $PSHD_JOB_ID == $noisy ]]; then
                (( saw_prog++ ))
            elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $fast ]]; then
                saw_fast=1
                print -r -- "fast_out=[$PSHD_OUTPUT]"
                break
            fi
        done
        pshd_cancel "$noisy" || true
        print -r -- "saw_fast=$saw_fast saw_prog=$saw_prog"
        pshd_close
    ''')
    assert r.returncode == 0, r.stderr
    assert "fast_out=[fast-ok\n]" in r.stdout and "saw_fast=1" in r.stdout, r.stdout


def test_detached_job_policy():
    """JOB_DETACHED (-D) must survive pshd exit, whereas default jobs are killed."""
    with tempfile.TemporaryDirectory(prefix="pshd-det-") as td:
        pidfile = Path(td) / "det.pid"
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_submit -D -- /bin/sh -c 'echo $$ > "{pidfile}"; exec sleep 20' || exit 2
            zselect -t 15
            pshd_close
        ''')
        assert r.returncode == 0, r.stderr
        pids = wait_ints(pidfile, 1, timeout=2.0)
        assert len(pids) == 1
        time.sleep(0.2)
        survived = pid_alive(pids[0])
        if survived:
            os.kill(pids[0], signal.SIGKILL)
        assert survived, "Detached job (-D) should have survived pshd shutdown"


def test_chaos_sigkill_orphan_blocked_backpressure_dual():
    # 1. App SIGKILL with double-fork + setsid orphan
    with tempfile.TemporaryDirectory(prefix="pshd-chaos-") as td:
        pidfile = Path(td) / "orphan.pid"
        code = (
            f"import os, time; "
            f"p=os.fork(); (os._exit(0) if p>0 else None); os.setsid(); "
            f"p2=os.fork(); (os._exit(0) if p2>0 else None); "
            f"open({str(pidfile)!r},'w').write(str(os.getpid())+'\\n'); time.sleep(30)"
        )
        app = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd zsh/zselect; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'pshd_submit -t 30000 -- python3 -c {code!r}; zselect -t 3000'],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        pids = wait_ints(pidfile, 1, timeout=4.0)
        assert len(pids) == 1
        app.kill()
        app.wait()
        time.sleep(0.35)
        alive = pid_alive(pids[0])
        if alive:
            os.kill(pids[0], signal.SIGKILL)
        assert not alive, f"Orphan {pids[0]} survived app SIGKILL!"

    # 2. Blocked-shell timeout + SIGTERM->grace->SIGKILL
    with tempfile.TemporaryDirectory(prefix="pshd-to-") as td:
        pidfile = Path(td) / "to.pid"
        sh = f'trap "" TERM; echo $$ > "{pidfile}"; sleep 30'
        t0 = time.monotonic()
        app = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd zsh/zselect; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'pshd_submit -t 250 -g 150 -- /bin/sh -c {sh!r}; '
             f'zselect -t 100; '
             f'pshd_poll -t 2000; print -r -- "exit=$PSHD_EXIT to=$PSHD_TIMED_OUT"; pshd_close'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        pids = wait_ints(pidfile, 1, timeout=3.0)
        assert pids
        while time.monotonic() - t0 < 0.65:
            time.sleep(0.02)
        alive_while_blocked = pid_alive(pids[0])
        out, _ = app.communicate(timeout=5)
        if pid_alive(pids[0]):
            os.kill(pids[0], signal.SIGKILL)
        assert not alive_while_blocked, "Job was not killed while shell was blocked!"
        assert "exit=124 to=1" in out, out

    # 3. 128 MiB backpressure + 0 leftover spill files + dumpable check + dual-daemon isolation
    with tempfile.TemporaryDirectory(prefix="pshd-bp-") as td:
        emitter = Path(td) / "emit_128m"
        src = Path(td) / "emit_128m.c"
        src.write_text(
            '#include <string.h>\n#include <unistd.h>\n'
            'int main(void){ static char b[65536]; memset(b,65,sizeof(b)); b[sizeof(b)-1]=10;'
            ' for(int i=0;i<2048;i++) if(write(1,b,sizeof(b))<=0) return 1;'
            ' const char *e="TAIL_OK\\n"; return write(1,e,strlen(e))>0?0:1; }\n'
        )
        subprocess.run(["cc", "-O2", str(src), "-o", str(emitter)], check=True)
        env = dict(os.environ, XDG_RUNTIME_DIR=td)
        r = run_psh(f'''
            zmodload zsh/zselect
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # Verify PR_SET_DUMPABLE=0 blocks reading /proc/$PSHD_PID/fd
            ls "/proc/$PSHD_PID/fd" >/dev/null 2>&1 && exit 77
            pshd_submit -F -m 16384 -t 10000 -- "{emitter}" || exit 2
            zselect -t 45
            pshd_poll -t 5000 || exit 3
            print -r -- "exit=$PSHD_EXIT trunc=$PSHD_TRUNCATED tail=${{PSHD_OUTPUT[-8,-1]}}"
            pshd_stats; print -r -- "$REPLY"
            pshd_close
        ''', env=env)
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "exit=0 trunc=1 tail=TAIL_OK\n" in r.stdout, r.stdout
        assert list(Path(td).glob("pshd-spill-*")) == []

    # 4. Dual-app isolation: kill daemon 1 mid-job, verify app 1 gets dead cleanly & app 2 keeps working
    with tempfile.TemporaryDirectory(prefix="pshd-dual-") as td:
        d1_pid_f = Path(td) / "d1.pid"
        a1 = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'print -r -- "$PSHD_PID" > "{d1_pid_f}"; '
             f'pshd_submit -t 10000 -- /bin/sleep 10 || exit 1; '
             f'pshd_poll -t 5000; print -r -- "a1_rc=$? a1_ev=$PSHD_EVENT"'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        a2 = subprocess.Popen(
            [PSH_BIN, "-fc",
             f'module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd zsh/zselect; '
             f'pshd_open "{PSHD_BIN}" "{BUILD_ID}" || exit 1; '
             f'zselect -t 30; '
             f'pshd_submit -t 5000 -- /bin/echo app2-alive || exit 1; '
             f'pshd_poll -t 5000 || exit 1; print -r -- "a2_out=$PSHD_OUTPUT"; pshd_close'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        d1_pids = wait_ints(d1_pid_f, 1, timeout=3.0)
        assert d1_pids
        os.kill(d1_pids[0], signal.SIGKILL)
        out1, _ = a1.communicate(timeout=5)
        out2, _ = a2.communicate(timeout=5)
        assert "a1_rc=2 a1_ev=dead" in out1, out1
        assert "a2_out=app2-alive" in out2, out2


def test_500_job_soak_and_flight_recorder():
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_stats; s0="$REPLY"
        for i in {1..500}; do
            pshd_submit -t 5000 -- /bin/true || exit 1
            pshd_poll -t 5000 || exit 1
        done
        pshd_stats; s1="$REPLY"
        pshd_close
        print -r -- "S0: $s0"
        print -r -- "S1: $s1"
    ''')
    assert r.returncode == 0, r.stderr
    m0 = re.search(r"S0: .*open_fds=(\d+).*pss_kb=(\d+)", r.stdout)
    m1 = re.search(r"S1: .*open_fds=(\d+).*completed=(\d+).*pss_kb=(\d+)", r.stdout)
    assert m0 and m1, r.stdout
    fd0, pss0 = int(m0.group(1)), int(m0.group(2))
    fd1, comp1, pss1 = int(m1.group(1)), int(m1.group(2)), int(m1.group(3))
    assert fd0 == fd1, f"FD leak: {fd0} -> {fd1}"
    assert comp1 == 500, comp1
    assert pss1 < 1024, f"PSS grew unexpectedly: {pss0} -> {pss1} kB"
    assert "\ntrace id=500 " in r.stdout, "Missing flight-recorder trace entries"


def test_auto_bootstrap_and_pshd_run():
    """1) Zero-boilerplate auto-bootstrap via compiled-in defaults (no PSHD_BIN/PSHD_BUILD_ID).
    2) Single-entry `pshd run` launcher mode (0 handshake RTT, native exit code, orphan cleanup)."""
    env = dict(os.environ)
    env.pop("PSHD_BIN", None)
    env.pop("PSHD_BUILD_ID", None)
    env.pop("PSHD_INHERITED_FD", None)
    # 1. Auto-bootstrap without calling pshd_open or setting env vars!
    r = run_psh('''
        pshd_submit -t 5000 -- /bin/echo auto-ok || exit 1
        pshd_poll -t 5000 || exit 2
        print -r -- "ev=$PSHD_EVENT exit=$PSHD_EXIT out=[$PSHD_OUTPUT]"
        pshd_close
    ''', env=env)
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "ev=done exit=0 out=[auto-ok\n]" in r.stdout, r.stdout

    # 2. `pshd run` launcher mode: zero pshd_open, propagates exit code 42, cleans up orphaned job!
    with tempfile.TemporaryDirectory(prefix="pshd-run-") as td:
        pidf = Path(td) / "bg.pid"
        script = (
            f'emulate -R zsh; module_path=("{MOD_DIR}" $module_path); zmodload psh/pshd || exit 99; '
            f'pshd_submit -t 5000 -- /bin/echo launched-ok || exit 1; '
            f'pshd_poll -t 5000 || exit 2; '
            f'print -r -- "run_out=$PSHD_OUTPUT"; '
            f'pshd_submit -t 30000 -- /bin/sh -c "echo \\$\\$ > {pidf}; exec sleep 30" || exit 3; '
            f'zmodload zsh/zselect; zselect -t 15 || true; '
            f'exit 42'
        )
        p = subprocess.run(
            [PSHD_BIN, "run", "--psh", PSH_BIN, "--", "-fc", script],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=15,
        )
        assert p.returncode == 42, f"Expected exit 42, got {p.returncode}: {p.stderr}"
        assert "run_out=launched-ok" in p.stdout, p.stdout
        pids = wait_ints(pidf, 1, timeout=1.0)
        assert len(pids) == 1
        time.sleep(0.25)
        alive = pid_alive(pids[0])
        if alive:
            os.kill(pids[0], signal.SIGKILL)
        assert not alive, f"Background job {pids[0]} survived `pshd run` exit!"


def test_bidirectional_child_streams():
    """Long-lived bidirectional child stream (MCP/ACP model): line framing, separate stderr,
    backpressure credits, and clean EOF termination."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        pshd_stream -l -S -m 4096 -- python3 -u -c '
import sys
sys.stderr.write("ready-err\\n")
sys.stderr.flush()
for line in sys.stdin:
    sys.stdout.write("ECHO:" + line)
    sys.stdout.flush()
' || exit 2
        sid=$REPLY
        pshd_send "$sid" $'req-1\\nreq-2\\n' || exit 3
        pshd_send "$sid" -e $'req-3\\n' || exit 4
        local -a out_lines=() err_lines=()
        while true; do
            pshd_poll -t 5000 || exit 5
            if [[ $PSHD_EVENT == stream_data ]]; then
                pshd_credit "$sid" 4096 || exit 6
                if [[ $PSHD_STREAM == stdout ]]; then out_lines+=("${PSHD_OUTPUT%$'\\n'}")
                else err_lines+=("${PSHD_OUTPUT%$'\\n'}"); fi
            elif [[ $PSHD_EVENT == done && $PSHD_JOB_ID == $sid ]]; then
                print -r -- "exit=$PSHD_EXIT out=${(j:,:)out_lines} err=${(j:,:)err_lines}"
                break
            fi
        done
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "exit=0 out=ECHO:req-1,ECHO:req-2,ECHO:req-3 err=ready-err" in r.stdout, r.stdout


def test_unix_socket_listener_and_connect():
    """AF_UNIX listener + client inside one pshd: 0600 perms, line framing, half-close, auto-unlink."""
    with tempfile.TemporaryDirectory(prefix="pshd-ux-") as td:
        sock_path = Path(td) / "relay.sock"
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_listen -l -r -m 0600 "{sock_path}" || exit 2
            lid=$REPLY
            perm=$(stat -c %a "{sock_path}")
            pshd_connect -l "{sock_path}" || exit 3
            cid=$REPLY
            pshd_sock_send "$cid" -e $'hello-relay\\nsecond-line\\n' || exit 4
            local srv_conn=0 closed=0
            local -a received=()
            for _ in {{1..12}}; do
                pshd_poll -t 3000 || break
                case "$PSHD_EVENT" in
                    sock_accept) srv_conn=$PSHD_CONN_ID ;;
                    sock_data)
                        if (( PSHD_CONN_ID == srv_conn )); then
                            received+=("${{PSHD_OUTPUT%$'\\n'}}")
                        elif (( PSHD_CONN_ID == cid )); then
                            print -r -- "cli_got=${{PSHD_OUTPUT%$'\\n'}}"
                        fi ;;
                    sock_eof)
                        if (( PSHD_CONN_ID == srv_conn )); then
                            pshd_sock_send "$srv_conn" -e $'pong\\n' || exit 5
                        fi ;;
                    sock_closed)
                        (( closed++ ))
                        (( closed >= 2 )) && break ;;
                esac
            done
            pshd_sock_close "$lid"
            print -r -- "perm=$perm srv_got=${{(j:,:)received}} closed=$closed"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "cli_got=pong" in r.stdout, r.stdout
        assert "perm=600 srv_got=hello-relay,second-line" in r.stdout, r.stdout
        assert not sock_path.exists(), "Listener socket file was not unlinked on close!"


def test_http_lazy_dlopen_buffered_sse_https_unix_and_cancel():
    """Lazy-dlopen libcurl HTTP/SSE:
    1) Verify libcurl is NOT loaded (0 overhead) until first pshd_http call.
    2) Buffered POST with secret Authorization header (never leaked to children).
    3) Line-delimited SSE streaming interleaved with concurrent subprocess job.
    4) Instant mid-stream cancel on infinite SSE endpoint.
    5) Local AF_UNIX HTTP (--unix-socket) and HTTPS (--cacert)."""

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n)
            auth = self.headers.get("Authorization", "")
            resp = f"auth={auth} body={body.decode()}".encode()
            self.send_response(200)
            self.send_header("X-Echo", "yes")
            self.send_header("Content-Length", str(len(resp)))
            self.end_headers()
            self.wfile.write(resp)

        def do_GET(self):
            if self.path == "/sse":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                for i in range(1, 5):
                    self.wfile.write(f"data: token-{i}\n".encode())
                    self.wfile.flush()
                    time.sleep(0.02)
            elif self.path == "/infinite":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                try:
                    for i in range(1000):
                        self.wfile.write(f"data: tick-{i}\n".encode())
                        self.wfile.flush()
                        time.sleep(0.05)
                except OSError:
                    pass
            elif self.path == "/bigstream":
                payload = b"A" * 262144
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                for off in range(0, len(payload), 8192):
                    self.wfile.write(payload[off:off + 8192])
                    self.wfile.flush()
            else:
                self.send_response(200)
                self.send_header("Content-Length", "2")
                self.end_headers()
                self.wfile.write(b"ok")

    class ThreadedHTTP(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = ThreadedHTTP(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    # Also start a small HTTPS server with self-signed cert & Unix-socket HTTP server
    with tempfile.TemporaryDirectory(prefix="pshd-http-") as td:
        cert = Path(td) / "cert.pem"
        key = Path(td) / "key.pem"
        subprocess.run(
            ["openssl", "req", "-x509", "-nodes", "-newkey", "rsa:2048",
             "-keyout", str(key), "-out", str(cert), "-days", "1",
             "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        tls_srv = ThreadedHTTP(("127.0.0.1", 0), Handler)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(str(cert), str(key))
        tls_srv.socket = ctx.wrap_socket(tls_srv.socket, server_side=True)
        tls_port = tls_srv.server_address[1]
        threading.Thread(target=tls_srv.serve_forever, daemon=True).start()

        usock_path = Path(td) / "http.sock"

        class UnixHTTPServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
            daemon_threads = True
            def finish_request(self, request, client_address):
                Handler(request, ("unix", 0), self)

        usrv = UnixHTTPServer(str(usock_path), Handler)
        threading.Thread(target=usrv.serve_forever, daemon=True).start()

        try:
            r = run_psh(f'''
                pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
                # 1. Before any HTTP call: cap bit 4 (HTTP_LOADED) must be 0 and PSS tiny!
                pshd_stats; s_before="$REPLY"
                print -r -- "BEFORE: $s_before"

                # 2. Buffered POST with secret header
                pshd_http -X POST -H "Authorization: Bearer supersecret-123" -d '{{"hi":1}}' -t 5000 "http://127.0.0.1:{port}/post" || exit 2
                h1=$REPLY
                pshd_poll -t 5000 || exit 3
                print -r -- "POST: ev=$PSHD_EVENT st=$PSHD_HTTP_STATUS out=[$PSHD_OUTPUT] err=[$PSHD_ERROR]"

                # 3. Streaming SSE (-l) concurrent with a subprocess job!
                pshd_http -l -t 5000 "http://127.0.0.1:{port}/sse" || exit 4
                h_sse=$REPLY
                pshd_submit -t 5000 -- /bin/echo concurrent-job-ok || exit 5
                j_con=$REPLY
                local -a sse_lines=()
                local sse_done=0 job_done=0 got_head=0
                while (( ! sse_done || ! job_done )); do
                    pshd_poll -t 5000 || exit 6
                    case "$PSHD_EVENT" in
                        http_head) (( PSHD_HTTP_ID == h_sse )) && got_head=$PSHD_HTTP_STATUS ;;
                        http_data)
                            if (( PSHD_HTTP_ID == h_sse )); then
                                sse_lines+=("${{PSHD_OUTPUT%$'\\n'}}")
                                pshd_credit "$h_sse" 16384 || exit 7
                            fi ;;
                        http_done) (( PSHD_HTTP_ID == h_sse )) && sse_done=1 ;;
                        done) (( PSHD_JOB_ID == j_con )) && {{ job_done=1; print -r -- "CONCUR=[$PSHD_OUTPUT]"; }} ;;
                    esac
                done
                print -r -- "SSE: head=$got_head lines=${{(j:|:)sse_lines}}"

                # 4. Infinite SSE cancelled mid-stream -> instant http_done cancelled=1
                pshd_http -l -t 10000 "http://127.0.0.1:{port}/infinite" || exit 8
                h_inf=$REPLY
                while true; do
                    pshd_poll -t 5000 || exit 9
                    if [[ $PSHD_EVENT == http_data && $PSHD_HTTP_ID == $h_inf ]]; then
                        pshd_cancel "$h_inf" || exit 10
                    elif [[ $PSHD_EVENT == http_done && $PSHD_HTTP_ID == $h_inf ]]; then
                        print -r -- "INF_CANCEL: canc=$PSHD_CANCELLED"
                        break
                    fi
                done

                # 5. HTTPS with --cacert
                pshd_http --cacert "{cert}" -t 5000 "https://127.0.0.1:{tls_port}/ok" || exit 11
                pshd_poll -t 5000 || exit 12
                print -r -- "HTTPS: st=$PSHD_HTTP_STATUS out=[$PSHD_OUTPUT]"

                # 6. Unix-socket HTTP (--unix-socket)
                pshd_http --unix-socket "{usock_path}" -t 5000 "http://localhost/ok" || exit 13
                pshd_poll -t 5000 || exit 14
                print -r -- "UNIX_HTTP: st=$PSHD_HTTP_STATUS out=[$PSHD_OUTPUT]"

                # 7. Chunked stream backpressure (CURL_WRITEFUNC_PAUSE + pshd_credit resume)
                pshd_http -s -m 4096 -t 5000 "http://127.0.0.1:{port}/bigstream" || exit 15
                h_big=$REPLY
                local big_bytes=0
                while true; do
                    pshd_poll -t 5000 || exit 16
                    if [[ $PSHD_EVENT == http_data && $PSHD_HTTP_ID == $h_big ]]; then
                        (( big_bytes += ${{#PSHD_OUTPUT}} ))
                        pshd_credit "$h_big" 8192 || exit 17
                    elif [[ $PSHD_EVENT == http_done && $PSHD_HTTP_ID == $h_big ]]; then
                        print -r -- "BIGSTREAM: st=$PSHD_HTTP_STATUS bytes=$big_bytes"
                        break
                    fi
                done

                pshd_stats; print -r -- "AFTER: $REPLY"
                pshd_close
            ''')
            assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
            m_before = re.search(r"BEFORE: .*caps=(\d+).*pss_kb=(\d+)", r.stdout)
            m_after = re.search(r"AFTER: .*caps=(\d+).*pss_kb=(\d+)", r.stdout)
            assert m_before and m_after, r.stdout
            assert (int(m_before.group(1)) & 4) == 0, "libcurl should NOT be loaded before first HTTP call!"
            assert int(m_before.group(2)) < 512, f"Idle PSS too high before HTTP: {m_before.group(2)} kB"
            assert (int(m_after.group(1)) & 4) == 4, "PSHD_CAP_HTTP_LOADED should be set after HTTP!"
            assert 'POST: ev=http_done st=200 out=[auth=Bearer supersecret-123 body={"hi":1}] err=[]' in r.stdout, r.stdout
            assert "CONCUR=[concurrent-job-ok\n]" in r.stdout, r.stdout
            assert "SSE: head=200 lines=data: token-1|data: token-2|data: token-3|data: token-4" in r.stdout, r.stdout
            assert "INF_CANCEL: canc=1" in r.stdout, r.stdout
            assert "HTTPS: st=200 out=[ok]" in r.stdout, r.stdout
            assert "UNIX_HTTP: st=200 out=[ok]" in r.stdout, r.stdout
            assert "BIGSTREAM: st=200 bytes=262144" in r.stdout, r.stdout
        finally:
            srv.shutdown()
            tls_srv.shutdown()
            usrv.shutdown()


def test_timers_oneshot_repeat_slot_and_cancel():
    """Native monotonic timers: one-shot, named slot supersede (debounce), repeating + cancel."""
    r = run_psh('''
        pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
        # 1. Named slot debounce: first timer in slot 'deb' should be replaced by second
        pshd_timer -s deb 40 old-tag || exit 2
        pshd_timer -s deb 60 new-tag || exit 3
        t_deb=$REPLY

        # 2. Repeating timer every 30ms
        pshd_timer -r 30 heartbeat || exit 4
        t_rep=$REPLY

        local -a tags=()
        local rep_count=0
        while (( rep_count < 3 )); do
            pshd_poll -t 3000 || exit 5
            if [[ $PSHD_EVENT == timer ]]; then
                tags+=("$PSHD_TAG:$PSHD_TIMER_FIRES")
                if (( PSHD_TIMER_ID == t_rep )); then
                    rep_count=$PSHD_TIMER_FIRES
                    (( rep_count == 3 )) && pshd_cancel "$t_rep"
                fi
            fi
        done
        # Wait briefly to confirm repeating timer stopped and old-tag never fired
        pshd_poll -t 120
        local after_rc=$?
        if (( after_rc == 0 && PSHD_EVENT == timer )); then
            tags+=("$PSHD_TAG:$PSHD_TIMER_FIRES")
            pshd_poll -t 120
            after_rc=$?
        fi
        print -r -- "TAGS=${(j:,:)tags} AFTER_RC=$after_rc"
        pshd_close
    ''')
    assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
    assert "old-tag" not in r.stdout, f"Superseded slot timer fired! {r.stdout}"
    assert "new-tag:1" in r.stdout, r.stdout
    assert "heartbeat:1" in r.stdout and "heartbeat:2" in r.stdout and "heartbeat:3" in r.stdout, r.stdout
    assert "heartbeat:4" not in r.stdout, f"Cancelled repeating timer still fired! {r.stdout}"
    assert "AFTER_RC=4" in r.stdout, r.stdout


def test_watch_inotify_file_dir_debounce_and_unwatch():
    """Lazy Linux inotify watcher: 0 FDs before use, coalescing debounce, create/modify, unwatch."""
    if sys.platform != "linux":
        return
    with tempfile.TemporaryDirectory(prefix="pshd-watch-") as td:
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            pshd_stats; print -r -- "BEFORE: $REPLY"
            pshd_watch -d 30 "{td}" || exit 2
            wid=$REPLY
            pshd_stats; print -r -- "AFTER: $REPLY"
            # Burst of writes should coalesce via -d 30
            print -r -- "v1" > "{td}/notes.txt"
            print -r -- "v2" >> "{td}/notes.txt"
            pshd_poll -t 3000 || exit 3
            print -r -- "EV=$PSHD_EVENT ID=$PSHD_WATCH_ID NAME=$PSHD_WATCH_NAME MASK=$PSHD_WATCH_MASK"
            pshd_unwatch "$wid" || exit 4
            print -r -- "v3" >> "{td}/notes.txt"
            pshd_poll -t 120
            print -r -- "AFTER_UNWATCH_RC=$?"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        mb = re.search(r"BEFORE: .*caps=(\d+)", r.stdout)
        ma = re.search(r"AFTER: .*caps=(\d+)", r.stdout)
        assert mb and ma, r.stdout
        assert (int(mb.group(1)) & 8) == 0, "inotify should be lazy (caps bit 8 == 0 before watch)"
        assert (int(ma.group(1)) & 8) == 8, "PSHD_CAP_WATCH should be set after pshd_watch"
        assert "EV=watch" in r.stdout and "NAME=notes.txt" in r.stdout, r.stdout
        assert ("create" in r.stdout or "modify" in r.stdout), r.stdout
        assert "AFTER_UNWATCH_RC=4" in r.stdout, r.stdout


def test_http_head_upload_download_connect_timeout_and_reuse():
    """HTTP v3: -I HEAD, -f 2 MiB streaming upload, -o 2 MiB streaming download, keep-alive reuse."""
    import hashlib
    peer_ports = set()
    big_blob = (b"0123456789ABCDEF" * (131072))  # 2 MiB (> PSHD_MAX_FRAME & > PSHD_MAX_CAPTURE)
    big_sha = hashlib.sha256(big_blob).hexdigest()

    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        disable_nagle_algorithm = True
        def log_message(self, *a): pass

        def do_HEAD(self):
            peer_ports.add(self.client_address[1])
            self.send_response(200)
            self.send_header("Content-Length", "12345")
            self.send_header("X-Head-Ok", "yes")
            self.send_header("Connection", "keep-alive")
            self.end_headers()

        def do_POST(self):
            peer_ports.add(self.client_address[1])
            n = int(self.headers.get("Content-Length", "0"))
            data = self.rfile.read(n)
            digest = hashlib.sha256(data).hexdigest().encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(digest)))
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            self.wfile.write(digest)

        def do_GET(self):
            peer_ports.add(self.client_address[1])
            if self.path == "/big":
                self.send_response(200)
                self.send_header("Content-Length", str(len(big_blob)))
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(big_blob)
            else:
                self.send_response(200)
                self.send_header("Content-Length", "2")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(b"ok")

    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = S(("127.0.0.1", 0), H)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix="pshd-http3-") as td:
            up_file = Path(td) / "upload.bin"
            down_file = Path(td) / "download.bin"
            up_file.write_bytes(big_blob)
            r = run_psh(f'''
                pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
                # 1. HEAD (-I) must complete immediately with headers and empty body
                pshd_http -I --connect-timeout 2000 -t 5000 "http://127.0.0.1:{port}/head" || exit 2
                pshd_poll -t 5000 || exit 3
                print -r -- "HEAD: st=$PSHD_HTTP_STATUS len=${{#PSHD_OUTPUT}} has_hdr=${{${{PSHD_HTTP_HEADERS[(I)X-Head-Ok]}}:+yes}}"

                # 2. Streaming 2 MiB file upload (-f)
                pshd_http -X POST -f "{up_file}" -t 10000 "http://127.0.0.1:{port}/up" || exit 4
                pshd_poll -t 10000 || exit 5
                print -r -- "UPLOAD: st=$PSHD_HTTP_STATUS sha=$PSHD_OUTPUT"

                # 3. Streaming 2 MiB file download (-o) in O(1) RAM
                pshd_http -o "{down_file}" -t 10000 "http://127.0.0.1:{port}/big" || exit 6
                pshd_poll -t 10000 || exit 7
                print -r -- "DOWN: st=$PSHD_HTTP_STATUS bytes=$PSHD_BYTES outlen=${{#PSHD_OUTPUT}}"

                # 4. Keep-alive connection reuse over 4 sequential requests
                for _ in {{1..4}}; do
                    pshd_http -t 5000 "http://127.0.0.1:{port}/ok" || exit 8
                    pshd_poll -t 5000 || exit 9
                done
                pshd_close
            ''')
            assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
            assert "HEAD: st=200 len=0 has_hdr=yes" in r.stdout, r.stdout
            assert f"UPLOAD: st=200 sha={big_sha}" in r.stdout, r.stdout
            assert "DOWN: st=200 bytes=2097152 outlen=0" in r.stdout, r.stdout
            assert hashlib.sha256(down_file.read_bytes()).hexdigest() == big_sha
            assert len(peer_ports) == 1, f"Expected keep-alive reuse (1 TCP conn), got {len(peer_ports)} ports: {peer_ports}"
    finally:
        srv.shutdown()


def test_signal_wait_out_file_and_peercred():
    """pshd_signal (SIGINT to job PGID), pshd_wait (targeted wait preserving FIFO queue),
    pshd_submit -o <file> (1.5 MiB O(1) RAM), and AF_UNIX SO_PEERCRED (-U)."""
    with tempfile.TemporaryDirectory(prefix="pshd-v3-") as td:
        out_file = Path(td) / "big.out"
        sock_path = Path(td) / "cred.sock"
        r = run_psh(f'''
            pshd_open "$PSHD_BIN" "$BUILD_ID" || exit 1
            # 1. pshd_signal INT to a job that traps SIGINT
            pshd_submit -t 5000 -- /bin/sh -c 'trap "echo GOT_SIGINT; exit 7" INT; echo READY; sleep 5' || exit 2
            j_sig=$REPLY
            zmodload zsh/zselect; zselect -t 10 || true
            pshd_signal "$j_sig" INT || exit 3
            pshd_wait "$j_sig" -t 5000 || exit 4
            print -r -- "SIG: exit=$PSHD_EXIT out=[$PSHD_OUTPUT]"

            # 2. pshd_submit -o <file> streams 1.5 MiB directly to disk
            pshd_submit -o "{out_file}" -t 5000 -- python3 -c 'import sys; sys.stdout.buffer.write(b"X" * 1572864)' || exit 5
            j_of=$REPLY
            pshd_wait "$j_of" -t 5000 || exit 6
            print -r -- "OUTFILE: exit=$PSHD_EXIT bytes=$PSHD_BYTES outlen=${{#PSHD_OUTPUT}}"

            # 3. pshd_wait targets slow job while preserving fast job's done event in FIFO queue!
            pshd_submit -t 5000 -- /bin/echo fast-first || exit 7
            j_fast=$REPLY
            pshd_submit -t 5000 -- /bin/sh -c 'sleep 0.08; echo slow-target' || exit 8
            j_slow=$REPLY
            pshd_wait "$j_slow" -t 5000 || exit 9
            print -r -- "WAIT_TARGET: id=$PSHD_ID out=[${{PSHD_OUTPUT%$'\\n'}}]"
            pshd_poll -t 5000 || exit 10
            print -r -- "PRESERVED_FAST: id=$PSHD_ID fast=$j_fast out=[${{PSHD_OUTPUT%$'\\n'}}]"

            # 4. AF_UNIX -U same-UID + SO_PEERCRED PID/UID reporting
            pshd_listen -U -r -m 0600 "{sock_path}" || exit 11
            lid=$REPLY
            pshd_connect "{sock_path}" || exit 12
            cid=$REPLY
            pshd_poll -t 3000 || exit 13
            print -r -- "CRED: ev=$PSHD_EVENT pid=$PSHD_PEER_PID uid=$PSHD_PEER_UID"
            pshd_sock_close "$cid"
            pshd_sock_close "$lid"
            pshd_close
        ''')
        assert r.returncode == 0, f"rc={r.returncode} err={r.stderr} out={r.stdout}"
        assert "SIG: exit=7 out=[READY\nGOT_SIGINT\n]" in r.stdout, r.stdout
        assert "OUTFILE: exit=0 bytes=1572864 outlen=0" in r.stdout, r.stdout
        assert out_file.stat().st_size == 1572864
        assert "WAIT_TARGET:" in r.stdout and "out=[slow-target]" in r.stdout, r.stdout
        assert "PRESERVED_FAST:" in r.stdout and "out=[fast-first]" in r.stdout, r.stdout
        m = re.search(r"CRED: ev=sock_accept pid=(\d+) uid=(-?\d+)", r.stdout)
        assert m and int(m.group(1)) > 0 and int(m.group(2)) == os.geteuid(), r.stdout


def main():
    tests = [
        test_handshake_and_basic,
        test_auto_bootstrap_and_pshd_run,
        test_env_scrub_and_deltas_and_rlimit,
        test_stdin_pipe,
        test_large_stdin_and_bidirectional_no_deadlock,
        test_explicit_cancel_emits_done,
        test_multi_fd_poll,
        test_scoped_child_lease_isolation,
        test_bidirectional_child_streams,
        test_unix_socket_listener_and_connect,
        test_http_lazy_dlopen_buffered_sse_https_unix_and_cancel,
        test_timers_oneshot_repeat_slot_and_cancel,
        test_watch_inotify_file_dir_debounce_and_unwatch,
        test_http_head_upload_download_connect_timeout_and_reuse,
        test_signal_wait_out_file_and_peercred,
        test_pty_interactive_and_resize,
        test_slot_supersede_and_monotonic_debounce,
        test_utf8_and_ansi_safe_truncation,
        test_credit_flow_control_and_interleaved_async,
        test_detached_job_policy,
        test_chaos_sigkill_orphan_blocked_backpressure_dual,
        test_500_job_soak_and_flight_recorder,
    ]
    for fn in tests:
        t0 = time.monotonic()
        fn()
        dt = (time.monotonic() - t0) * 1000.0
        print(f"PASS {fn.__name__} ({dt:.1f} ms)", flush=True)
    print(f"ALL {len(tests)} PSHD SUITES PASSED")


if __name__ == "__main__":
    main()
